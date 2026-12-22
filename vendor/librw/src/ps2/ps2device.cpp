#ifdef RW_PS2

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <kernel.h>
#include <dma.h>
#include <draw.h>
#include <gs_psm.h>
#include <graph.h>
#include <math3d.h>

#include "../rwbase.h"
#include "../rwerror.h"
#include "../rwplg.h"
#include "../rwpipeline.h"
#include "../rwobjects.h"
#include "../rwengine.h"
#include "../rwanim.h"
#include "../rwplugins.h"
#include "../rwrender.h"
#include "rwps2.h"
#include "rwps2plg.h"
#include "rwps2impl.h"

#define PLUGIN_ID 2

namespace rw {
namespace ps2 {

static qword_t dmaPacket[16384] __attribute__((aligned(64)));
static uint32 renderState[32];
static void *renderStatePtr[32];
static bool gsSetupDone = false;
static int32 drawBufIdx = 0;
static framebuffer_t fb[2];
static zbuffer_t zb;
static const uint32 TEX_VRAM_BASE_BLOCK = 420 * 32;
static const int32 TEX_CACHE_SLOTS = 16;
static const uint32 TEX_SLOT_BLOCKS = 180;
static Raster *texCacheRaster[TEX_CACHE_SLOTS];
static uint32 texCacheClock = 0;
static float occGrid[28][40];


static qword_t *batchQ = nil;
static qword_t *batchTagPtr = nil;
static int32 batchTriCount = 0;
static uint64 batchPrim = 0;
static uint64 batchTex0 = ~0ULL;
static uint64 batchAlpha = ~0ULL;
static uint64 batchTest = ~0ULL;


bool
isSphereOccluded(float minX, float minY, float maxX, float maxY, float maxInvZ)
{
	int32 tx0 = (int32)(minX * (1.0f / 16.0f));
	int32 tx1 = (int32)(maxX * (1.0f / 16.0f));
	int32 ty0 = (int32)(minY * (1.0f / 16.0f));
	int32 ty1 = (int32)(maxY * (1.0f / 16.0f));
	if (tx0 < 0) tx0 = 0;
	if (ty0 < 0) ty0 = 0;
	if (tx1 > 39) tx1 = 39;
	if (ty1 > 27) ty1 = 27;
	if(tx0 > tx1 || ty0 > ty1)
		return false;
	for(int32 ty = ty0; ty <= ty1; ty++) {
		for(int32 tx = tx0; tx <= tx1; tx++){
			if(occGrid[ty][tx] <= maxInvZ)
				return false;
		}
	}
	return true;
}


static int32 lastBufIdx = -1;
static bool lastZEnable = false;

static void
flush3DBatch(void)
{
	if (!batchQ || batchTriCount <= 0) {
		batchQ = nil;
		batchTriCount = 0;
		return;
	}
	PACK_GIFTAG(batchTagPtr, GIF_SET_TAG(batchTriCount * 3, 0, 1, batchPrim, GIF_FLG_PACKED, 3), 0x512);
	batchQ = draw_finish(batchQ);
	SyncDCache(dmaPacket, batchQ);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, batchQ - dmaPacket, 0, 0);
	dma_wait_fast();
	batchQ = nil;
	batchTagPtr = nil;
	batchTriCount = 0;
}




static void
bindDrawBuffer(int32 idx, bool zEnable)
{
	flush3DBatch();
	if (lastBufIdx == idx && lastZEnable == zEnable)
		return;
	lastBufIdx = idx;
	lastZEnable = zEnable;
	
	zb.enable = zEnable ? DRAW_ENABLE : DRAW_DISABLE;
	zb.mask = zEnable ? 0 : 1;
	zb.method = zEnable ? ZTEST_METHOD_GREATER_EQUAL : ZTEST_METHOD_ALLPASS;

	qword_t *q = dmaPacket;
	q = draw_setup_environment(q, 0, &fb[idx], &zb);
	q = draw_primitive_xyoffset(q, 0, 2048.0f - 320.0f, 2048.0f - 224.0f);
	q = draw_finish(q);
	SyncDCache(dmaPacket, q);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, q - dmaPacket, 0, 0);
	dma_wait_fast();
}

static void
ensureGsSetup(void)
{
	if(gsSetupDone)
		return;
	gsSetupDone = true;

	for(int i = 0; i < 2; i++){
		fb[i].width = 640;
		fb[i].height = 448;
		fb[i].mask = 0;
		fb[i].psm = GS_PSM_32;
		fb[i].address = i * 140 * 2048;
	}

	zb.enable = DRAW_ENABLE;
	zb.mask = 0;
	zb.method = ZTEST_METHOD_GREATER_EQUAL;
	zb.zsm = GS_PSM_32;
	zb.address = 280 * 2048;

	graph_initialize(fb[1].address, 640, 448, GS_PSM_32, 0, 0);
	graph_set_framebuffer_filtered(fb[1].address, 640, GS_PSM_32, 0, 0);
	graph_enable_output();

	blend_t blend;
	blend.color1 = BLEND_COLOR_SOURCE;
	blend.color2 = BLEND_COLOR_DEST;
	blend.alpha  = BLEND_ALPHA_SOURCE;
	blend.color3 = BLEND_COLOR_DEST;
	blend.fixed_alpha = 0x80;

	qword_t *q = dmaPacket;
	q = draw_setup_environment(q, 0, &fb[drawBufIdx], &zb);
	q = draw_primitive_xyoffset(q, 0, 2048.0f - 320.0f, 2048.0f - 224.0f);
	q = draw_alpha_blending(q, 0, &blend);
	q = draw_finish(q);
	SyncDCache(dmaPacket, q);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, q - dmaPacket, 0, 0);
	dma_wait_fast();
}
static void
uploadNonNewStyleTexture(Raster *raster, Ps2Raster *natras, uint32 tbp, uint32 cbp)
{
	uint64 tex0 = natras->tex0;
	uint32 psm  = (uint32)((tex0 >> 20) & 0x3F);
	uint32 tbw  = (uint32)((tex0 >> 14) & 0x3F);

	int32 w = raster->width;
	int32 h = raster->height;
	int32 depth = raster->depth;

	int32 minW = 8, minH = 1;
	switch(psm){
	case 0x0: // PSMCT32
		minW = 2; minH = 1; break;
	case 0x2: // PSMCT16
	case 0xA: // PSMCT16S
		minW = 4; minH = 1; break;
	case 0x13: // PSMT8
		minW = 8; minH = 1;
		if(natras->flags & Ps2Raster::SWIZZLED8){ minW = 16; minH = 4; }
		break;
	case 0x14: // PSMT4
		minW = 8; minH = 1;
		if(natras->flags & Ps2Raster::SWIZZLED4){ minW = 32; minH = 4; }
		break;
	default:
		minW = 8; minH = 1; break;
	}
	int32 mipw = w < minW ? minW : w;
	int32 miph = h < minH ? minH : h;

	uint32 dst_psm = psm;
	uint32 dst_tbw = tbw;
	uint32 reg_w = (uint32)mipw;
	uint32 reg_h = (uint32)miph;

	if((natras->flags & Ps2Raster::SWIZZLED8) && psm == 0x13){
		dst_psm = 0;   // PSMCT32
		dst_tbw = tbw / 2;
		reg_w = (uint32)(mipw / 2);
		reg_h = (uint32)(miph / 2);
	}else if((natras->flags & Ps2Raster::SWIZZLED4) && psm == 0x14){
		dst_psm = 2;   // PSMCT16
		dst_tbw = tbw / 2;
		reg_w = (uint32)(mipw / 2);
		reg_h = (uint32)(miph / 2);
	}

	uint32 base_bytes = (uint32)((mipw * miph * depth / 8 + 15) & ~15);
	if(base_bytes > natras->pixelSize)
		base_bytes = natras->pixelSize;
	uint32 sz_qwords = base_bytes / 16;
	if(sz_qwords > 15000)   // nao cabe no dmaPacket com seguranca
		sz_qwords = 15000;

	// BITBLTBUF: low32 = src(SBW,SPSM), high32 = dst(DBP,DBW,DPSM)
	uint32 src_low  = (dst_psm << 24) | (dst_tbw << 16) | 0;
	uint32 dst_high = (dst_psm << 24) | (dst_tbw << 16) | (tbp & 0x3FFF);

	qword_t *q = dmaPacket;

	// BITBLTBUF (0x50)
	PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
	q++;
	q->dw[0] = ((uint64)src_low) | ((uint64)dst_high << 32);
	q->dw[1] = 0x50;
	q++;

	// TRXPOS (0x51)
	PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
	q++;
	q->dw[0] = 0;
	q->dw[1] = 0x51;
	q++;

	// TRXREG (0x52)
	PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
	q++;
	q->dw[0] = (uint64)reg_w | ((uint64)reg_h << 32);
	q->dw[1] = 0x52;
	q++;

	// TRXDIR (0x53) = host->local
	PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
	q++;
	q->dw[0] = 0;
	q->dw[1] = 0x53;
	q++;

	// IMAGE tag + dados do nivel base
	PACK_GIFTAG(q, GIF_SET_TAG(sz_qwords, 0, 0, 0, GIF_FLG_IMAGE, 0), 0);
	q++;
	memcpy(q, natras->data, base_bytes);
	q += sz_qwords;

	// Paleta (se houver)
	if(cbp != 0 && natras->paletteSize > 0 && raster->palette){
		uint32 cpsm = (uint32)((tex0 >> 51) & 0xF);
		uint32 palW = (raster->format & Raster::PAL8) ? 16 : 8;
		uint32 palH = (raster->format & Raster::PAL8) ? 16 : 2;
		uint32 pal_bytes = natras->paletteSize;
		uint32 psz_qwords = pal_bytes / 16;
		if(psz_qwords > 15000)
			psz_qwords = 15000;

		uint32 p_src_low = (cpsm << 24) | (1 << 16);
		uint32 p_dst_high = (cpsm << 24) | (1 << 16) | (cbp & 0x3FFF);

		// BITBLTBUF (0x50)
		PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
		q++;
		q->dw[0] = ((uint64)p_src_low) | ((uint64)p_dst_high << 32);
		q->dw[1] = 0x50;
		q++;

		// TRXPOS (0x51)
		PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
		q++;
		q->dw[0] = 0;
		q->dw[1] = 0x51;
		q++;

		// TRXREG (0x52)
		PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
		q++;
		q->dw[0] = (uint64)palW | ((uint64)palH << 32);
		q->dw[1] = 0x52;
		q++;

		// TRXDIR (0x53) = host->local
		PACK_GIFTAG(q, GIF_SET_TAG(1, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
		q++;
		q->dw[0] = 0;
		q->dw[1] = 0x53;
		q++;

		// IMAGE tag + paleta
		PACK_GIFTAG(q, GIF_SET_TAG(psz_qwords, 0, 0, 0, GIF_FLG_IMAGE, 0), 0);
		q++;
		memcpy(q, (uint8*)raster->palette, pal_bytes);
		q += psz_qwords;
	}

	q = draw_finish(q);
	SyncDCache(dmaPacket, q);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, q - dmaPacket, 0, 0);
	dma_wait_fast();
}
static uint64
uploadTextureToVram(Raster *raster)
{
	if(!raster)
		return 0;
	if(raster->parent)
		raster = raster->parent;
	Ps2Raster *natras = GETPS2RASTEREXT(raster);
	if(!natras || !natras->data)
		return 0;

	uint32 totalBytes = natras->pixelSize + natras->paletteSize;
	uint32 neededBlocks = (totalBytes + 255) / 256;
	if(natras->paletteBase + 16 > neededBlocks)
		neededBlocks = natras->paletteBase + 16;

	int32 slot = -1;
	bool hit = false;
	if(neededBlocks <= TEX_SLOT_BLOCKS){
		for(int32 i = 0; i < TEX_CACHE_SLOTS; i++){
			if(texCacheRaster[i] == raster){
				slot = i;
				hit = true;
				break;
			}
		}
		if(!hit){
			slot = (int32)(texCacheClock % TEX_CACHE_SLOTS);
			texCacheClock++;
			texCacheRaster[slot] = raster;
		}
	}else{
		slot = 0;
		for(int32 i = 0; i < TEX_CACHE_SLOTS; i++)
			texCacheRaster[i] = nil;
	}

	uint32 tbp = TEX_VRAM_BASE_BLOCK + (uint32)slot * TEX_SLOT_BLOCKS;
	uint32 cbp = natras->paletteSize ? (tbp + natras->paletteBase) : 0;

	if(!hit){
		flush3DBatch();
		if(natras->flags & Ps2Raster::NEWSTYLE){
			Ps2Raster::PixelPtr *pp = (Ps2Raster::PixelPtr*)natras->data;
			uint32 *xfer = (uint32*)(natras->data + 0x10);
			for(int32 i = 0; i < pp->numTransfers; i++){
				uint32 origDstBase = xfer[9] & 0x3FFF;
				uint32 newDstBase = (tbp + origDstBase) & 0x3FFF;
				uint32 savedXfer9 = xfer[9];
				xfer[9] = (xfer[9] & ~0x3FFF) | newDstBase;

				SyncDCache(natras->data, natras->data + natras->dataSize);
				dma_channel_send_normal(DMA_CHANNEL_GIF, xfer + 4, 2, 0, 0);
				dma_wait_fast();

				uint32 qwc = xfer[12] & 0xFFFF;
				void *gifData = (void*)(uintptr)xfer[13];
				dma_channel_send_normal(DMA_CHANNEL_GIF, gifData, qwc, 0, 0);
				dma_wait_fast();

				qword_t *fq = draw_finish(dmaPacket);
				SyncDCache(dmaPacket, fq);
				dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, fq - dmaPacket, 0, 0);
				dma_wait_fast();

				xfer[9] = savedXfer9;
				xfer += 16;
			}
		} else {
			uploadNonNewStyleTexture(raster, natras, tbp, cbp);
		}
	}

	uint64 tex0 = natras->tex0;
	tex0 = (tex0 & ~0x3FFFULL) | (tbp & 0x3FFFULL);
	tex0 = (tex0 & ~(0x3FFFULL << 37)) | ((uint64)(cbp & 0x3FFF) << 37);
	tex0 &= ~(0x3ULL << 35);
	return tex0;
}
static void
ps2BeginUpdate(Camera *cam)
{
	ensureGsSetup();
}

static void
ps2EndUpdate(Camera *cam)
{
	flush3DBatch();
	dma_wait_fast();
}

static void
ps2ClearCamera(Camera *cam, RGBA *col, uint32 mode)
{
	flush3DBatch();
	ensureGsSetup();
	if (mode & Camera::CLEARZ) {
		memset(occGrid, 0, sizeof(occGrid));
		lastBufIdx = -1;
		zb.enable = DRAW_ENABLE;
		zb.mask = 0;
		zb.method = ZTEST_METHOD_ALLPASS;
		qword_t *q = dmaPacket;
		q = draw_setup_environment(q, 0, &fb[drawBufIdx], &zb);
		q = draw_finish(q);
		SyncDCache(dmaPacket, q);
		dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, q - dmaPacket, 0, 0);
		dma_wait_fast();
	}
	qword_t *q = dmaPacket;
	uint8 r = col ? col->red : 0;
	uint8 g = col ? col->green : 0;
	uint8 b = col ? col->blue : 0;
	q = draw_clear(q, 0, 2048.0f - 320.0f, 2048.0f - 224.0f, 640.0f, 448.0f, r, g, b);
	q = draw_finish(q);
	SyncDCache(dmaPacket, q);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, q - dmaPacket, 0, 0);
	dma_wait_fast();
	if (mode & Camera::CLEARZ)
		bindDrawBuffer(drawBufIdx, true);
}
static void
ps2ShowRaster(Raster *raster, uint32 flags)
{
	
	dma_wait_fast();
	graph_set_framebuffer_filtered(fb[drawBufIdx].address, 640, GS_PSM_32, 0, 0);
	drawBufIdx = 1 - drawBufIdx;
	bindDrawBuffer(drawBufIdx, true);
}

static void
ps2SetRenderState(int32 state, void *value)
{
	if(state >= 0 && state < 32){
		renderState[state] = (uint32)(uintptr)value;
		renderStatePtr[state] = value;
	}
}

static void*
ps2GetRenderState(int32 state)
{
	if(state >= 0 && state < 32)
		return renderStatePtr[state];
	return nil;
}
static void
draw2DVerts(prim_t *prim, Im2DVertex *v, int32 count)
{
	if(count <= 0)
		return;
	flush3DBatch();
	ensureGsSetup();
	bindDrawBuffer(drawBufIdx, false);

	Raster *texRas = (Raster*)renderStatePtr[TEXTURERASTER];
	uint64 tex0 = uploadTextureToVram(texRas);
	bool textured = (tex0 != 0);

	uint32 srcB = renderState[SRCBLEND];
	uint32 dstB = renderState[DESTBLEND];
	uint64 alphaReg;
	if(srcB == BLENDSRCALPHA && dstB == BLENDONE) {
		alphaReg = (0ULL << 0) | (2ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	} else if(srcB == BLENDONE && dstB == BLENDONE) {
		alphaReg = (0ULL << 0) | (2ULL << 2) | (2ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	} else {
		alphaReg = (0ULL << 0) | (1ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}
	
	uint32 aFunc = renderState[ALPHATESTFUNC];
	uint8 aRef = (uint8)((renderState[ALPHATESTREF] * 128) / 255);
	uint64 ate = 0, atst = 1;
	if (textured && aFunc == ALPHAGREATEREQUAL) {
		ate = 1;
		atst = (aRef > 0) ? 5 : 6;
	} else if(textured && aFunc == ALPHALESS) {
		ate = 1;
		atst = 2;
	}
	uint64 ztst = renderState[ZTESTENABLE] ? 2ULL : 1ULL;
	uint64 testReg = (ate << 0) | (atst << 1) | ((uint64)aRef << 4) | (1ULL << 16) | (ztst << 17);
	
	qword_t *q = dmaPacket;
	int32 nRegs = textured ? 5 : 2;
	PACK_GIFTAG(q, GIF_SET_TAG(nRegs, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
	q++;
	q->dw[0] = alphaReg; q->dw[1] = 0x42; q++;
	q->dw[0] = testReg; q->dw[1] = 0x47; q++;
	if(textured){
		uint64 wms = (renderState[TEXTUREADDRESSU] == Texture::CLAMP) ? 1ULL : 0ULL;
		uint64 wmt = (renderState[TEXTUREADDRESSV] == Texture::CLAMP) ? 1ULL : 0ULL;
		q->dw[0] = tex0; q->dw[1] = 0x06; q++;
		q->dw[0] = (1ULL << 5) | (1ULL << 6); q->dw[1] = 0x14; q++;
		q->dw[0] = (wms << 0) | (wmt << 2); q->dw[1] = 0x08; q++;
	}

	
	// PRIM: type (bits 0..2), IIP=1 (bit 3), TME=textured (bit 4), ABE=1 (bit 6)
	uint64 gsPrim = (uint64)(prim->type & 0x7) | (1ULL << 3) | ((textured ? 1ULL : 0ULL) << 4) | (1ULL << 6);
	PACK_GIFTAG(q, GIF_SET_TAG(count, 0, 1, gsPrim, GIF_FLG_PACKED, 3), 0x512);
	q++;

	for(int32 i = 0; i < count; i++){
		uint8 r = v[i].r > 255 ? 128 : (uint8)(v[i].r >> 1);
		uint8 g = v[i].g > 255 ? 128 : (uint8)(v[i].g >> 1);
		uint8 b = v[i].b > 255 ? 128 : (uint8)(v[i].b >> 1);
		uint8 a = v[i].a > 255 ? 128 : (uint8)(v[i].a >> 1);
		int32 x = (int32)((2048.0f - 320.0f + v[i].x) * 16.0f);
		int32 y = (int32)((2048.0f - 224.0f + v[i].y) * 16.0f);
		uint32 z = (uint32)(v[i].z * 16777215.0f);
		union { float f; uint32 u; } su, tv;
		su.f = v[i].u;
		tv.f = v[i].v;

		// 1) ST (S, T, Q=1.0)
		q->dw[0] = ((uint64)tv.u << 32) | (uint64)su.u;
		q->dw[1] = 0x3f800000ULL;
		q++;
		// 2) RGBAQ
		q->dw[0] = ((uint64)g << 32) | (uint64)r;
		q->dw[1] = ((uint64)a << 32) | (uint64)b;
		q++;
		// 3) XYZ2
		q->dw[0] = ((uint64)y << 32) | (uint64)x;
		q->dw[1] = (uint64)z;
		q++;
	}

	q = draw_finish(q);
	SyncDCache(dmaPacket, q);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, q - dmaPacket, 0, 0);
	dma_wait_fast();
}


static void
ps2Im2DRenderLine(void *vertices, int32 numVertices, int32 vert1, int32 vert2)
{
	Im2DVertex *v = (Im2DVertex*)vertices;
	Im2DVertex line[2] = { v[vert1], v[vert2] };
	prim_t prim;
	prim.type = PRIM_LINE;
	prim.shading = PRIM_SHADE_GOURAUD;
	prim.mapping = DRAW_DISABLE;
	prim.fogging = DRAW_DISABLE;
	prim.blending = DRAW_ENABLE;
	prim.antialiasing = DRAW_DISABLE;
	prim.mapping_type = PRIM_MAP_ST;
	prim.colorfix = PRIM_UNFIXED;
	draw2DVerts(&prim, line, 2);
}

static void
ps2Im2DRenderTriangle(void *vertices, int32 numVertices, int32 vert1, int32 vert2, int32 vert3)
{
	Im2DVertex *v = (Im2DVertex*)vertices;
	Im2DVertex tri[3] = { v[vert1], v[vert2], v[vert3] };
	prim_t prim;
	prim.type = PRIM_TRIANGLE;
	prim.shading = PRIM_SHADE_GOURAUD;
	prim.mapping = DRAW_DISABLE;
	prim.fogging = DRAW_DISABLE;
	prim.blending = DRAW_ENABLE;
	prim.antialiasing = DRAW_DISABLE;
	prim.mapping_type = PRIM_MAP_ST;
	prim.colorfix = PRIM_UNFIXED;
	draw2DVerts(&prim, tri, 3);
}

static void
ps2Im2DRenderPrimitive(PrimitiveType primType, void *vertices, int32 numVertices)
{
	prim_t prim;
	switch(primType){
	case PRIMTYPELINELIST: prim.type = PRIM_LINE; break;
	case PRIMTYPEPOLYLINE: prim.type = PRIM_LINE_STRIP; break;
	case PRIMTYPETRILIST:  prim.type = PRIM_TRIANGLE; break;
	case PRIMTYPETRISTRIP: prim.type = PRIM_TRIANGLE_STRIP; break;
	case PRIMTYPETRIFAN:   prim.type = PRIM_TRIANGLE_FAN; break;
	case PRIMTYPEPOINTLIST:prim.type = PRIM_POINT; break;
	default: return;
	}
	prim.shading = PRIM_SHADE_GOURAUD;
	prim.mapping = DRAW_DISABLE;
	prim.fogging = DRAW_DISABLE;
	prim.blending = DRAW_ENABLE;
	prim.antialiasing = DRAW_DISABLE;
	prim.mapping_type = PRIM_MAP_ST;
	prim.colorfix = PRIM_UNFIXED;
	draw2DVerts(&prim, (Im2DVertex*)vertices, numVertices);
}

struct ClipVert {
	V3d p;
	float u, v;
	float r, g, b, a;
};

static int32
clipPolyNearZ(const ClipVert *in, int32 inCount, float nearZ, ClipVert *out)
{
	int32 outCount = 0;
	for(int32 i = 0; i < inCount; i++){
		const ClipVert &cur = in[i];
		const ClipVert &prev = in[(i + inCount - 1) % inCount];
		bool curIn = (cur.p.z >= nearZ);
		bool prevIn = (prev.p.z >= nearZ);
		if(curIn != prevIn){
			float t = (nearZ - prev.p.z) / (cur.p.z - prev.p.z);
			ClipVert &v = out[outCount++];
			v.p.x = prev.p.x + t * (cur.p.x - prev.p.x);
			v.p.y = prev.p.y + t * (cur.p.y - prev.p.y);
			v.p.z = nearZ;
			v.u = prev.u + t * (cur.u - prev.u);
			v.v = prev.v + t * (cur.v - prev.v);
			v.r = prev.r + t * (cur.r - prev.r);
			v.g = prev.g + t * (cur.g - prev.g);
			v.b = prev.b + t * (cur.b - prev.b);
			v.a = prev.a + t * (cur.a - prev.a);
		}
		if(curIn){
			out[outCount++] = cur;
		}
	}
	return outCount;
}



static void
ps2Im2DRenderIndexedPrimitive(PrimitiveType primType, void *vertices, int32 numVertices, void *indices, int32 numIndices)
{
	Im2DVertex *v = (Im2DVertex*)vertices;
	uint16 *idx = (uint16*)indices;
	static Im2DVertex expanded[2048];
	int32 count = numIndices > 2048 ? 2048 : numIndices;
	for(int32 i = 0; i < count; i++)
		expanded[i] = v[idx[i]];
	ps2Im2DRenderPrimitive(primType, expanded, count);
}



void
render3DIndexedTriangles(Im3DVertex *verts, int32 numVerts, uint16 *indices, int32 numIndices, Matrix *world, bool isTriStrip)
{
	if(!verts || numVerts <= 0 || !indices || numIndices < 3)
		return;
	Camera *cam = engine->currentCamera;
	if(!cam)
		return;
	
	ensureGsSetup();
	bool zWrite = (renderState[ZWRITEENABLE] != 0) && (renderState[DESTBLEND] != BLENDONE);
	bindDrawBuffer(drawBufIdx, zWrite);

	Raster *texRas = (Raster*)renderStatePtr[TEXTURERASTER];
	uint64 tex0 = uploadTextureToVram(texRas);
	bool textured = (tex0 != 0);

	Matrix view, mat;
	Matrix::invertOrthonormal(&view, cam->getFrame()->getLTM());
	view.right.x = -view.right.x;
	view.up.x = -view.up.x;
	view.at.x = -view.at.x;
	view.pos.x = -view.pos.x;
	
	if(world)
		Matrix::mult(&mat, world, &view);
	else
		mat = view;
		
	static V3d vuOut[8192];
	static uint16 vuTag[8192];
	static uint16 curTag = 1;
	curTag++;
	if (curTag == 0) {
		memset(vuTag, 0, sizeof(vuTag));
		curTag = 1;
	}
	float vuMat[4][4] __attribute__((aligned(16))) = {
		{ mat.right.x, mat.right.y, mat.right.z, 0.0f },
		{ mat.up.x,    mat.up.y,    mat.up.z,    0.0f },
		{ mat.at.x,    mat.at.y,    mat.at.z,    0.0f },
		{ mat.pos.x,   mat.pos.y,   mat.pos.z,   1.0f }
	};
	asm volatile(
		"lqc2 $vf16, 0x00(%0)\n\t"
		"lqc2 $vf17, 0x10(%0)\n\t"
		"lqc2 $vf18, 0x20(%0)\n\t"
		"lqc2 $vf19, 0x30(%0)\n\t"
		: : "r"(vuMat) : "memory"
	);

	int32 maxV = numVerts > 8192 ? 8192 : numVerts;
	for (int32 j = 0; j < numIndices; j++) {
		uint16 vi = indices[j];
		if (vi < maxV && vuTag[vi] != curTag) {
			vuTag[vi] = curTag;
			float inVec[4] __attribute__((aligned(16))) = {
				verts[vi].position.x, verts[vi].position.y, verts[vi].position.z, 1.0f
			};
			float outVec[4] __attribute__((aligned(16)));
			asm volatile(
				"lqc2         $vf1, %1\n\t"
				"vmulax.xyzw  $ACC, $vf16, $vf1x\n\t"
				"vmadday.xyzw $ACC, $vf17, $vf1y\n\t"
				"vmaddaz.xyzw $ACC, $vf18, $vf1z\n\t"
				"vmaddw.xyzw  $vf2, $vf19, $vf0w\n\t"
				"sqc2         $vf2, %0\n\t"
				: "=m"(outVec) : "m"(inVec)
			);

			vuOut[vi].x = outVec[0];
			vuOut[vi].y = outVec[1];
			vuOut[vi].z = outVec[2];
		}
	}

	float nearZ = cam->nearPlane > 0.05f ? cam->nearPlane : 0.5f;
	float farZ  = cam->farPlane > nearZ ? cam->farPlane : 2000.0f;
	float invVwX = 320.0f / (cam->viewWindow.x > 0.001f ? cam->viewWindow.x : 1.0f);
	float invVwY = 224.0f / (cam->viewWindow.y > 0.001f ? cam->viewWindow.y : 1.0f);

	int32 step = isTriStrip ? 1 : 3;
	int32 limit = numIndices - 2;

	uint32 srcB = renderState[SRCBLEND];
	uint32 dstB = renderState[DESTBLEND];
	uint64 alphaReg;
	if(srcB == BLENDSRCALPHA && dstB == BLENDONE){
		alphaReg = (0ULL << 0) | (2ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}else if(srcB == BLENDONE && dstB == BLENDONE){
		alphaReg = (0ULL << 0) | (2ULL << 2) | (2ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}else if(srcB == BLENDZERO && dstB == BLENDINVSRCCOLOR){
		alphaReg = (2ULL << 0) | (1ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}else{
		alphaReg = (0ULL << 0) | (1ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}

	uint32 aFunc = renderState[ALPHATESTFUNC];
	uint8 aRef = (uint8)((renderState[ALPHATESTREF] * 128) / 255);
	uint64 ate = 0, atst = 1;
	if(aFunc == ALPHAGREATEREQUAL){
		ate = 1;
		atst = (aRef > 0) ? 5 : 6;
	}else if(aFunc == ALPHALESS){
		ate = 1;
		atst = 2;
	}
	uint64 ztst = renderState[ZTESTENABLE] ? 2ULL : 1ULL;
	uint64 testReg = (ate << 0) | (atst << 1) | ((uint64)aRef << 4) | (1ULL << 16) | (ztst << 17);

	bool stateChanged = (!batchQ) || (tex0 != batchTex0) || (alphaReg != batchAlpha) || (testReg != batchTest) || ((batchQ - dmaPacket) > 14500);
	if(stateChanged){
		flush3DBatch();
		batchTex0 = tex0;
		batchAlpha = alphaReg;
		batchTest = testReg;
		qword_t *q = dmaPacket;
		int32 nRegs = textured ? 5 : 2;
		PACK_GIFTAG(q, GIF_SET_TAG(nRegs, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
		q++;
		q->dw[0] = alphaReg; q->dw[1] = 0x42; q++;
		q->dw[0] = testReg;  q->dw[1] = 0x47; q++;
		if(textured){
			uint64 wms = (renderState[TEXTUREADDRESSU] == Texture::CLAMP) ? 1ULL : 0ULL;
			uint64 wmt = (renderState[TEXTUREADDRESSV] == Texture::CLAMP) ? 1ULL : 0ULL;
			q->dw[0] = tex0; q->dw[1] = 0x06; q++;
			q->dw[0] = (1ULL << 5) | (1ULL << 6); q->dw[1] = 0x14; q++;
			q->dw[0] = (wms << 0) | (wmt << 2); q->dw[1] = 0x08; q++;
		}
		batchTagPtr = q++;
		batchQ = q;
		batchTriCount = 0;
		batchPrim = (uint64)PRIM_TRIANGLE | (1ULL << 3) | ((textured ? 1ULL : 0ULL) << 4) | (1ULL << 6);

	}
	qword_t *q = batchQ;
	uint64 gsPrim = batchPrim;


	for(int32 i = 0; i < limit; i += step){
		uint16 i0 = indices[i];
		uint16 i1 = indices[i + 1];
		uint16 i2 = indices[i + 2];
		if(isTriStrip && (i & 1)){
			uint16 tmp = i1; i1 = i2; i2 = tmp;
		}
		if(i0 == i1 || i1 == i2 || i0 == i2)
			continue;
		if(i0 >= numVerts || i1 >= numVerts || i2 >= numVerts)
			continue;

				ClipVert inPoly[3], clipped[6];
		uint16 idx3[3] = { i0, i1, i2 };
		int32 behindCount = 0, farCount = 0;
		for(int k = 0; k < 3; k++){
			Im3DVertex *iv = &verts[idx3[k]];
			inPoly[k].p = vuOut[idx3[k]];
			if(inPoly[k].p.z < nearZ) behindCount++;
			if(inPoly[k].p.z > farZ) farCount++;
			inPoly[k].u = iv->u;
			inPoly[k].v = iv->v;
			inPoly[k].r = iv->r;
			inPoly[k].g = iv->g;
			inPoly[k].b = iv->b;
			inPoly[k].a = iv->a;
		}

		if(behindCount == 3 || farCount == 3)
			continue;

		int32 nClip = (behindCount == 0) ? 3 : clipPolyNearZ(inPoly, 3, nearZ, clipped);
		const ClipVert *poly = (behindCount == 0) ? inPoly : clipped;
		if(nClip < 3)
			continue;

				struct ScrVert {
			float sx, sy, invZ, uOverZ, vOverZ, r, g, b, a;
		};
		// no rendering outside the screen		
		ScrVert sbA[12], sbB[12];
		int32 sn = nClip;
		float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
		for(int32 k = 0; k < nClip; k++){
			float iz = 1.0f / poly[k].p.z;
			float sx = 320.0f + poly[k].p.x * iz * invVwX;
			float sy = 224.0f - poly[k].p.y * iz * invVwY;
			if(sx < minX) minX = sx;
			if(sx > maxX) maxX = sx;
			if(sy < minY) minY = sy;
			if(sy > maxY) maxY = sy;
			sbA[k].sx = sx;
			sbA[k].sy = sy;
			sbA[k].invZ = iz;
			sbA[k].uOverZ = poly[k].u * iz;
			sbA[k].vOverZ = poly[k].v * iz;
			sbA[k].r = poly[k].r;
			sbA[k].g = poly[k].g;
			sbA[k].b = poly[k].b;
			sbA[k].a = poly[k].a;
		}
		if(maxX < 0.0f || minX > 640.0f || maxY < 0.0f || minY > 448.0f)
			continue;

		bool need2DClip = (minX < -256.0f || maxX > 896.0f || minY < -192.0f || maxY > 640.0f);
	if(need2DClip){
		const float limits[4] = { -256.0f, 896.0f, -192.0f, 640.0f };
		for(int edge = 0; edge < 4 && sn >= 3; edge++){
				int32 outN = 0;
				for(int32 k = 0; k < sn; k++){
					const ScrVert &cur = sbA[k];
					const ScrVert &prev = sbA[(k + sn - 1) % sn];
					float cVal = (edge < 2) ? cur.sx : cur.sy;
					float pVal = (edge < 2) ? prev.sx : prev.sy;
					bool cIn = (edge & 1) ? (cVal <= limits[edge]) : (cVal >= limits[edge]);
					bool pIn = (edge & 1) ? (pVal <= limits[edge]) : (pVal >= limits[edge]);
					if(cIn != pIn){
						float t = (limits[edge] - pVal) / (cVal - pVal);
						ScrVert &nv = sbB[outN++];
						nv.sx = prev.sx + t * (cur.sx - prev.sx);
						nv.sy = prev.sy + t * (cur.sy - prev.sy);
						nv.invZ = prev.invZ + t * (cur.invZ - prev.invZ);
						nv.uOverZ = prev.uOverZ + t * (cur.uOverZ - prev.uOverZ);
						nv.vOverZ = prev.vOverZ + t * (cur.vOverZ - prev.vOverZ);
						nv.r = prev.r + t * (cur.r - prev.r);
						nv.g = prev.g + t * (cur.g - prev.g);
						nv.b = prev.b + t * (cur.b - prev.b);
						nv.a = prev.a + t * (cur.a - prev.a);
					}
					if(cIn)
						sbB[outN++] = cur;
				}
				sn = outN;
				for(int32 k = 0; k < sn; k++)
					sbA[k] = sbB[k];
			}
		}
		if(sn < 3)
			continue;

		
		for(int32 t = 1; t < sn - 1; t++){
			const ScrVert *tri[3] = { &sbA[0], &sbA[t], &sbA[t + 1] };
			float area = (tri[1]->sx - tri[0]->sx) * (tri[2]->sy - tri[0]->sy) - (tri[1]->sy - tri[0]->sy) * (tri[2]->sx - tri[0]->sx);
			if(area == 0.0f)
				continue;
			


						bool additive = (renderState[DESTBLEND] == BLENDONE);
			bool alphaBlend = (renderState[VERTEXALPHA] != 0) || additive;
			if(zWrite && !alphaBlend && ate == 0){
				float tMinX = tri[0]->sx, tMaxX = tri[0]->sx;
				float tMinY = tri[0]->sy, tMaxY = tri[0]->sy;
				float minInvZ = tri[0]->invZ;
				for(int32 k = 1; k < 3; k++){
					if(tri[k]->sx < tMinX) tMinX = tri[k]->sx;
					if(tri[k]->sx > tMaxX) tMaxX = tri[k]->sx;
					if(tri[k]->sy < tMinY) tMinY = tri[k]->sy;
					if(tri[k]->sy > tMaxY) tMaxY = tri[k]->sy;
					if(tri[k]->invZ < minInvZ) minInvZ = tri[k]->invZ;
				}
				int32 gx0 = (int32)(tMinX * (1.0f / 16.0f)) + 1;
				int32 gx1 = (int32)(tMaxX * (1.0f / 16.0f)) - 1;
				int32 gy0 = (int32)(tMinY * (1.0f / 16.0f)) + 1;
				int32 gy1 = (int32)(tMaxY * (1.0f / 16.0f)) - 1;
				if(gx0 < 0) gx0 = 0;
				if(gy0 < 0) gy0 = 0;
				if(gx1 > 39) gx1 = 39;
				if(gy1 > 27) gy1 = 27;
				if(gx0 <= gx1 && gy0 <= gy1){
					float x0 = tri[0]->sx, y0 = tri[0]->sy;
					float x1 = tri[1]->sx, y1 = tri[1]->sy;
					float x2 = tri[2]->sx, y2 = tri[2]->sy;
					float dx01 = x1 - x0, dy01 = y1 - y0;
					float dx12 = x2 - x1, dy12 = y2 - y1;
					float dx20 = x0 - x2, dy20 = y0 - y2;
					bool pos = (area > 0.0f);
					for(int32 ty = gy0; ty <= gy1; ty++){
						float py0 = ty * 16.0f, py1 = py0 + 16.0f;
						for(int32 tx = gx0; tx <= gx1; tx++){
							if(occGrid[ty][tx] >= minInvZ)
								continue;
							float px0 = tx * 16.0f, px1 = px0 + 16.0f;
							float cx[4] = { px0, px1, px0, px1 };
							float cy[4] = { py0, py0, py1, py1 };
							bool inside = true;
							for(int32 c = 0; c < 4; c++){
								float e0 = dx01 * (cy[c] - y0) - dy01 * (cx[c] - x0);
								float e1 = dx12 * (cy[c] - y1) - dy12 * (cx[c] - x1);
								float e2 = dx20 * (cy[c] - y2) - dy20 * (cx[c] - x2);
								if(pos ? (e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) : (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f)){
									inside = false;
									break;
								}
							}
							if(inside)
								occGrid[ty][tx] = minInvZ;
						}
					}
				}
			}
			uint64 triPrim = (uint64)PRIM_TRIANGLE | (1ULL << 3) | ((textured ? 1ULL : 0ULL) << 4) | ((alphaBlend ? 1ULL : 0ULL) << 6);

			if((q - dmaPacket) > 15000 || (batchTriCount > 0 && triPrim != gsPrim)){
				batchQ = q;
				batchPrim = gsPrim;
				flush3DBatch();
				q = dmaPacket;
				batchTagPtr = q++;
				batchTriCount = 0;
			}
			gsPrim = triPrim;

			for(int k = 0; k < 3; k++){
				int32 gx = (int32)((2048.0f - 320.0f + tri[k]->sx) * 16.0f);
				int32 gy = (int32)((2048.0f - 224.0f + tri[k]->sy) * 16.0f);

				float normZ = nearZ * tri[k]->invZ;
				if(normZ < 0.0f) normZ = 0.0f;
				if(normZ > 1.0f) normZ = 1.0f;
				uint32 gz = (uint32)(normZ * 16777215.0f);

				float br = tri[k]->r * 1.5f;
				float bg = tri[k]->g * 1.5f;
				float bb = tri[k]->b * 1.5f;
				uint8 r = br > 128.0f ? 128 : (uint8)br;
				uint8 g = bg > 128.0f ? 128 : (uint8)bg;
				uint8 b = bb > 128.0f ? 128 : (uint8)bb;
				uint8 a = (uint8)((int32)tri[k]->a >> 1);

				union { float f; uint32 u; } su, tv, qv;
				su.f = tri[k]->uOverZ;
				tv.f = tri[k]->vOverZ;
				qv.f = tri[k]->invZ;

				q->dw[0] = ((uint64)tv.u << 32) | (uint64)su.u;
				q->dw[1] = (uint64)qv.u;
				q++;
				q->dw[0] = ((uint64)g << 32) | (uint64)r;
				q->dw[1] = ((uint64)a << 32) | (uint64)b;
				q++;
				q->dw[0] = ((uint64)gy << 32) | (uint64)gx;
				q->dw[1] = (uint64)gz;
				q++;
			}

			
			batchTriCount++;
		}
	}

	batchQ = q;
	batchPrim = gsPrim;
}

extern "C" {
	extern uint32 vu1GenericPRS;
}
static uint32 prsSetupChain[256] __attribute__((aligned(64)));
static bool prsCodeLoaded = false;

bool
renderNativeMeshGenericPRS(InstanceData *inst, Matrix *world, RGBAf ambCol, V3d lightDir, RGBAf lightCol, RGBA matCol, bool isTriStrip)
{
	if(!inst || !inst->data || inst->dataSize == 0)
		return false;
	uint32 *firstTag = (uint32*)inst->data;
	if((firstTag[0] & 0x70000000) != 0x60000000)
		return false;
	Camera *cam = engine->currentCamera;
	if(!cam)
		return false;

	flush3DBatch();
	ensureGsSetup();
	bool zWrite = (renderState[ZWRITEENABLE] != 0) && (renderState[DESTBLEND] != BLENDONE);
	bindDrawBuffer(drawBufIdx, zWrite);

	Raster *texRas = (Raster*)renderStatePtr[TEXTURERASTER];
	uint64 tex0 = uploadTextureToVram(texRas);
	bool textured = (tex0 != 0);

	uint32 srcB = renderState[SRCBLEND];
	uint32 dstB = renderState[DESTBLEND];
	uint64 alphaReg;
	if(srcB == BLENDSRCALPHA && dstB == BLENDONE){
		alphaReg = (0ULL << 0) | (2ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}else if(srcB == BLENDONE && dstB == BLENDONE){
		alphaReg = (0ULL << 0) | (2ULL << 2) | (2ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}else if(srcB == BLENDZERO && dstB == BLENDINVSRCCOLOR){
		alphaReg = (2ULL << 0) | (1ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}else{
		alphaReg = (0ULL << 0) | (1ULL << 2) | (0ULL << 4) | (1ULL << 6) | (0x80ULL << 32);
	}

	uint32 aFunc = renderState[ALPHATESTFUNC];
	uint8 aRef = (uint8)((renderState[ALPHATESTREF] * 128) / 255);
	uint64 ate = 0, atst = 1;
	if(aFunc == ALPHAGREATEREQUAL){
		ate = 1;
		atst = (aRef > 0) ? 5 : 6;
	}else if(aFunc == ALPHALESS){
		ate = 1;
		atst = 2;
	}
	uint64 ztst = renderState[ZTESTENABLE] ? 2ULL : 1ULL;
	uint64 testReg = (ate << 0) | (atst << 1) | ((uint64)aRef << 4) | (1ULL << 16) | (ztst << 17);

	qword_t *gq = dmaPacket;
	int32 nRegs = textured ? 5 : 2;
	PACK_GIFTAG(gq, GIF_SET_TAG(nRegs, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
	gq++;
	gq->dw[0] = alphaReg; gq->dw[1] = 0x42; gq++;
	gq->dw[0] = testReg;  gq->dw[1] = 0x47; gq++;
	if(textured){
		uint64 wms = (renderState[TEXTUREADDRESSU] == Texture::CLAMP) ? 1ULL : 0ULL;
		uint64 wmt = (renderState[TEXTUREADDRESSV] == Texture::CLAMP) ? 1ULL : 0ULL;
		gq->dw[0] = tex0; gq->dw[1] = 0x06; gq++;
		gq->dw[0] = (1ULL << 5) | (1ULL << 6); gq->dw[1] = 0x14; gq++;
		gq->dw[0] = (wms << 0) | (wmt << 2); gq->dw[1] = 0x08; gq++;
	}
	gq = draw_finish(gq);
	SyncDCache(dmaPacket, gq);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, gq - dmaPacket, 0, 0);
	dma_wait_fast();

	Matrix view, mat, invWorld;
	Matrix::invertOrthonormal(&view, cam->getFrame()->getLTM());
	view.right.x = -view.right.x;
	view.up.x    = -view.up.x;
	view.at.x    = -view.at.x;
	view.pos.x   = -view.pos.x;
	if(world){
		Matrix::mult(&mat, world, &view);
		Matrix::invertOrthonormal(&invWorld, world);
	}else{
		mat = view;
		invWorld.setIdentity();
	}

	float nearZ = cam->nearPlane > 0.05f ? cam->nearPlane : 0.5f;
	float farZ  = cam->farPlane > nearZ ? cam->farPlane : 2000.0f;
	float delta = 1.0f / (farZ - nearZ);
	float halfInvVwX = 0.5f / (cam->viewWindow.x > 0.001f ? cam->viewWindow.x : 1.0f);
	float halfInvVwY = 0.5f / (cam->viewWindow.y > 0.001f ? cam->viewWindow.y : 1.0f);
	float zScale = nearZ * 16777215.0f;

	bool additive = (dstB == BLENDONE);
	bool alphaBlend = (renderState[VERTEXALPHA] != 0) || additive;
	uint64 gsPrim = (uint64)(isTriStrip ? PRIM_TRIANGLE_STRIP : PRIM_TRIANGLE) |
	                (1ULL << 3) | ((textured ? 1ULL : 0ULL) << 4) | ((alphaBlend ? 1ULL : 0ULL) << 6);
	uint64 gifLo = GIF_SET_TAG(0, 1, 1, gsPrim, GIF_FLG_PACKED, 3);
	uint64 gifHi = 0x512ULL;

	// 8 qwords de luzes em 0x3D0..0x3D7
	float lights[8][4];
	memset(lights, 0, sizeof(lights));
	lights[0][0] = invWorld.right.x; lights[0][1] = invWorld.right.y; lights[0][2] = invWorld.right.z; lights[0][3] = 1.0f;
	lights[1][0] = invWorld.up.x;    lights[1][1] = invWorld.up.y;    lights[1][2] = invWorld.up.z;    lights[1][3] = 0.0f;
	lights[2][0] = invWorld.at.x;    lights[2][1] = invWorld.at.y;    lights[2][2] = invWorld.at.z;    lights[2][3] = 0.0f;
	lights[4][0] = ambCol.red * 128.0f;
	lights[4][1] = ambCol.green * 128.0f;
	lights[4][2] = ambCol.blue * 128.0f;
	uint32 ambType = 2; memcpy(&lights[4][3], &ambType, 4);
	lights[5][0] = lightCol.red * 128.0f;
	lights[5][1] = lightCol.green * 128.0f;
	lights[5][2] = lightCol.blue * 128.0f;
	uint32 dirType = 1; memcpy(&lights[5][3], &dirType, 4);
	lights[6][0] = lightDir.x; lights[6][1] = lightDir.y; lights[6][2] = lightDir.z; lights[6][3] = 0.0f;

	// 16 qwords de constantes em 0x3F0..0x3FF (valores exatos do skyinst.c)
	float high[16][4];
	memset(high, 0, sizeof(high));
	high[0][0] =  mat.right.x * halfInvVwX + 0.5f * mat.right.z;
	high[0][1] = -mat.right.y * halfInvVwY + 0.5f * mat.right.z;
	high[0][3] =  mat.right.z;

	high[1][0] =  mat.up.x * halfInvVwX + 0.5f * mat.up.z;
	high[1][1] = -mat.up.y * halfInvVwY + 0.5f * mat.up.z;
	high[1][3] =  mat.up.z;

	high[2][0] =  mat.at.x * halfInvVwX + 0.5f * mat.at.z;
	high[2][1] = -mat.at.y * halfInvVwY + 0.5f * mat.at.z;
	high[2][3] =  mat.at.z;

	high[3][0] =  mat.pos.x * halfInvVwX + 0.5f * mat.pos.z;
	high[3][1] = -mat.pos.y * halfInvVwY + 0.5f * mat.pos.z;
	high[3][2] =  1.0f;
	high[3][3] =  mat.pos.z;

	high[4][0] = high[4][1] = high[4][2] = high[4][3] = nearZ;
	high[5][0] = high[5][1] = high[5][2] = high[5][3] = farZ;
	high[6][0] = 640.0f / (2047.9374f - 320.0f);
	high[6][1] = 448.0f / (2047.9374f - 224.0f);
	high[7][0] = 640.0f;
	high[7][1] = 448.0f;
	high[7][2] = zScale;
	high[7][3] = 0.0f;
	high[8][0] = 0.0f;
	high[8][1] = 0.0f;
	high[8][2] = 0.0f;
	high[8][3] = 0.0f;
	high[9][0] = 2048.0f;
	high[9][1] = 2048.0f;
	memcpy(&high[10][0], &gifLo, 8);
	memcpy(&high[10][2], &gifHi, 8);
	high[11][0] = (matCol.red   / 255.0f) * 0.75f;
	high[11][1] = (matCol.green / 255.0f) * 0.75f;
	high[11][2] = (matCol.blue  / 255.0f) * 0.75f;
	high[11][3] = (matCol.alpha / 255.0f) * 0.5f;
	high[12][0] = 1.0f; high[12][1] = 0.0f; high[12][2] = 1.0f; high[12][3] = 0.0f;
	high[13][0] = 2047.9374f - 320.0f;
	high[13][1] = 1.0f / (2047.9374f - 320.0f);
	high[13][2] = -2.0f * farZ * nearZ * delta;
	high[13][3] = farZ;
	high[14][0] = 2047.9374f - 224.0f;
	high[14][1] = 1.0f / (2047.9374f - 224.0f);
	high[14][2] = (farZ + nearZ) * delta;
	high[14][3] = nearZ;
	uint32 vuSwitch = isTriStrip ? (2 | 8) : (2 | 4 | 8);
	memcpy(&high[15][0], &vuSwitch, 4);

	uint32 *vp = prsSetupChain;
	if(!prsCodeLoaded){
		prsCodeLoaded = true;
		*vp++ = 0x50000000;
		*vp++ = (uint32)(uintptr)&vu1GenericPRS;
		*vp++ = 0x13000000;
		*vp++ = 0x00000000;
	}

	*vp++ = 0x10000000 | 26;
	*vp++ = 0x00000000;
	*vp++ = 0x03000000 | 0x000;
	*vp++ = 0x02000000 | 0x114;

	*vp++ = 0x00000000;
	*vp++ = 0x00000000;
	*vp++ = 0x01000404;
	*vp++ = 0x6C000000 | (8 << 16) | 0x3D0;
	memcpy(vp, lights, sizeof(lights)); vp += 32;

	*vp++ = 0x00000000;
	*vp++ = 0x00000000;
	*vp++ = 0x01000404;
	*vp++ = 0x6C000000 | (16 << 16) | 0x3F0;
	memcpy(vp, high, sizeof(high)); vp += 64;

	*vp++ = 0x50000000;
	*vp++ = (uint32)(uintptr)inst->data;
	*vp++ = 0x00000000;
	*vp++ = 0x00000000;

	*vp++ = 0x10000000 | 1;
	*vp++ = 0x00000000;
	*vp++ = 0x11000000;
	*vp++ = 0x06000000;
	*vp++ = 0x00000000;
	*vp++ = 0x00000000;

	*vp++ = 0x70000000;
	*vp++ = 0x00000000;
	*vp++ = 0x00000000;
	*vp++ = 0x00000000;

	SyncDCache(prsSetupChain, vp);
	SyncDCache(inst->data, inst->data + inst->dataSize);
	*(volatile uint32*)0x10003C10 = 1;
	dma_channel_send_chain(DMA_CHANNEL_VIF1, prsSetupChain, 0, DMA_FLAG_TRANSFERTAG, 0);
	dma_channel_wait(DMA_CHANNEL_VIF1, 0);
	return true;
}


static Im3DVertex *im3dVerts = nil;
static int32 im3dNumVerts = 0;
static Matrix im3dWorld;
static bool im3dHasWorld = false;

void
ps2Im3DTransform(void *vertices, int32 numVertices, Matrix *world, uint32 flags)
{
	im3dVerts = (Im3DVertex*)vertices;
	im3dNumVerts = numVertices;
	if(world) {
		im3dWorld = *world;
		im3dHasWorld = true;
	}else {
		im3dHasWorld = false;
	}
}



void
ps2Im3DRenderIndexedPrimitive(PrimitiveType primType, void *indices, int32 numIndices)
{
	if(primType == PRIMTYPETRILIST || primType == PRIMTYPETRISTRIP) {
		render3DIndexedTriangles(im3dVerts, im3dNumVerts, (uint16*)indices, numIndices, im3dHasWorld ? &im3dWorld : nil, primType == PRIMTYPETRISTRIP);
	}
}
			
void ps2Im3DRenderPrimitive(PrimitiveType primType)
{
	if (!im3dVerts || im3dNumVerts < 3)
		return;
	static uint16 seqIdx[2048];
	int32 n = im3dNumVerts > 2048 ? 2048 : im3dNumVerts;
	for (int32 i = 0; i < n; i++) {
		seqIdx[i] = (uint16)i;
	}
	ps2Im3DRenderIndexedPrimitive(primType, seqIdx, n);
}

void ps2Im3DEnd(void)
{
	im3dVerts = nil;
	im3dNumVerts = 0;
}

static int
ps2DeviceSystem(DeviceReq req, void *arg0, int32 n)
{
	switch(req) {
	case DEVICEGETNUMSUBSYSTEMS:
		return 1;
	case DEVICEGETCURRENTSUBSYSTEM:
		return 0;
	case DEVICEGETSUBSSYSTEMINFO:
		if(arg0){
			SubSystemInfo *info = (SubSystemInfo*)arg0;
			strcpy(info->name, "PS2 GS");
		}
		return 1;
	case DEVICEGETNUMVIDEOMODES:
		return 1;
	case DEVICEGETCURRENTVIDEOMODE:
		return 0;
	case DEVICEGETVIDEOMODEINFO:
		if(arg0) {
			VideoMode *mode = (VideoMode*)arg0;
			mode->width = 640;
			mode->height = 448;
			mode->depth = 32;
			mode->flags = VIDEOMODEEXCLUSIVE;
		}
		return 1;
	default:
		break;
	}
	return 1;
}

Device renderdevice = {
	16777215.0f, 0.0f,
	ps2BeginUpdate,
	ps2EndUpdate,
	ps2ClearCamera,
	ps2ShowRaster,
	null::rasterRenderFast,
	ps2SetRenderState,
	ps2GetRenderState,
	ps2Im2DRenderLine,
	ps2Im2DRenderTriangle,
	ps2Im2DRenderPrimitive,
	ps2Im2DRenderIndexedPrimitive,
	ps2Im3DTransform,
	ps2Im3DRenderPrimitive,
	ps2Im3DRenderIndexedPrimitive,
	ps2Im3DEnd,
	ps2DeviceSystem
};

}
}

#endif

