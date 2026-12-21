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
static Raster *uploadedRaster = nil;
static const uint32 TEX_VRAM_BASE_BLOCK = 420 * 32;

static int32 lastBufIdx = -1;
static bool lastZEnable = false;
static void flush3DBatch(void);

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

	uint32 tbp = TEX_VRAM_BASE_BLOCK;
	uint32 cbp = natras->paletteSize ? (tbp + natras->paletteBase) : 0;

	if(uploadedRaster != raster){
		flush3DBatch();
		uploadedRaster = raster;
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

static qword_t *batchQ = nil;
static qword_t *batchTagPtr = nil;
static int32 batchTriCount = 0;
static uint64 batchPrim = 0;
static uint64 batchTex0 = ~0ULL;
static uint64 batchAlpha = ~0ULL;
static uint64 batchTest = ~0ULL;

static void
flush3DBatch(void)
{
	if(!batchQ || batchTriCount <= 0){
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
		ScrVert sbA[12], sbB[12];
		int32 sn = nClip;
		bool need2DClip = false;
		for(int32 k = 0; k < nClip; k++){
			float iz = 1.0f / poly[k].p.z;
			sbA[k].sx = 320.0f + poly[k].p.x * iz * invVwX;
			sbA[k].sy = 224.0f - poly[k].p.y * iz * invVwY;
			sbA[k].invZ = iz;
			sbA[k].uOverZ = poly[k].u * iz;
			sbA[k].vOverZ = poly[k].v * iz;
			sbA[k].r = poly[k].r;
			sbA[k].g = poly[k].g;
			sbA[k].b = poly[k].b;
			sbA[k].a = poly[k].a;
			if(sbA[k].sx < -1600.0f || sbA[k].sx > 2240.0f || sbA[k].sy < -1700.0f || sbA[k].sy > 2140.0f)
				need2DClip = true;
		}
		if(need2DClip){
			const float limits[4] = { -1600.0f, 2240.0f, -1700.0f, 2140.0f };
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

static Im3DVertex *im3dVerts = nil;
static int32 im3dNumVerts = 0;
static Matrix im3dWorld;
static bool im3dHasWorld = false;

static uint32 vif1Packet[256] __attribute__((aligned(64)));
static bool vu1CodeLoaded = false;

extern "C" {
	extern uint32 vu1_static_code;
	extern uint32 vu1_static_code_end;
}

bool
renderNativeMeshVU1(InstanceData *inst, Matrix *world, RGBAf ambCol, V3d lightDir, RGBAf lightCol, RGBA matCol, bool isTriStrip)
{
	if(!inst || !inst->data || inst->dataSize == 0)
		return false;

	
	uint32 *firstTag = (uint32*)inst->data;


	if((firstTag[0] & 0x70000000) != 0x60000000)
		return false;

	Camera *cam = (Camera*)engine->currentCamera;
	if(!cam || !cam->getFrame())
		return false;

	ensureGsSetup();
	bindDrawBuffer(drawBufIdx, true);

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

	qword_t *q = dmaPacket;
	int32 nRegs = textured ? 5 : 2;
	PACK_GIFTAG(q, GIF_SET_TAG(nRegs, 0, 0, 0, GIF_FLG_PACKED, 1), GIF_REG_AD);
	q++;
	q->dw[0] = alphaReg; q->dw[1] = 0x42; q++;
	q->dw[0] = testReg;  q->dw[1] = 0x47; q++;
	if(textured){
		q->dw[0] = tex0; q->dw[1] = 0x06; q++;
		q->dw[0] = (1ULL << 5) | (1ULL << 6); q->dw[1] = 0x14; q++;
		q->dw[0] = 0; q->dw[1] = 0x3F; q++;
	}
	q = draw_finish(q);
	SyncDCache(dmaPacket, q);
	dma_channel_send_normal(DMA_CHANNEL_GIF, dmaPacket, q - dmaPacket, 0, 0);
	dma_wait_fast();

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

	float nearZ = cam->nearPlane > 0.05f ? cam->nearPlane : 0.5f;
	float vwX = cam->viewWindow.x > 0.001f ? cam->viewWindow.x : 0.8f;
	float vwY = cam->viewWindow.y > 0.001f ? cam->viewWindow.y : 0.6f;
	float invVwX = 320.0f / vwX;
	float invVwY = 224.0f / vwY;
	float zScale = nearZ * 16777215.0f;

	float mvp[4][4] __attribute__((aligned(16)));
	mvp[0][0] = mat.right.x * invVwX; mvp[0][1] = -mat.right.y * invVwY; mvp[0][2] = 0.0f;   mvp[0][3] = mat.right.z;
	mvp[1][0] = mat.up.x * invVwX;    mvp[1][1] = -mat.up.y * invVwY;    mvp[1][2] = 0.0f;   mvp[1][3] = mat.up.z;
	mvp[2][0] = mat.at.x * invVwX;    mvp[2][1] = -mat.at.y * invVwY;    mvp[2][2] = 0.0f;   mvp[2][3] = mat.at.z;
	mvp[3][0] = mat.pos.x * invVwX;   mvp[3][1] = -mat.pos.y * invVwY;   mvp[3][2] = zScale; mvp[3][3] = mat.pos.z;


	bool additive = (dstB == BLENDONE);
	bool alphaBlend = (renderState[VERTEXALPHA] != 0) || additive || (matCol.alpha < 250);
	uint64 primType = isTriStrip ? (uint64)PRIM_TRIANGLE_STRIP : (uint64)PRIM_TRIANGLE;
	uint64 gsPrim = primType | (1ULL << 3) | ((textured ? 1ULL : 0ULL) << 4) | ((alphaBlend ? 1ULL : 0ULL) << 6);
	uint64 gifLo = GIF_SET_TAG(0, 1, 1, gsPrim, GIF_FLG_PACKED, 3);
	uint64 gifHi = 0x512ULL;

	float rScale = (matCol.red / 255.0f) * 0.75f;
	float gScale = (matCol.green / 255.0f) * 0.75f;
	float bScale = (matCol.blue / 255.0f) * 0.75f;
	float aScale = (matCol.alpha / 255.0f) * 0.5f;

	uint32 *vp = vif1Packet;
	if(!vu1CodeLoaded){
		vu1CodeLoaded = true;
		uint32 codeBytes = (uint8*)&vu1_static_code_end - (uint8*)&vu1_static_code;
		uint32 codeQwc = (codeBytes + 15) >> 4;
		uint32 numInstr = codeQwc * 2;
		*vp++ = 0x30000000 | codeQwc; // DMAref
		*vp++ = (uint32)(uintptr)&vu1_static_code;
		*vp++ = 0x11000000; // VIF_FLUSH
		*vp++ = 0x4A000000 | ((numInstr & 0xFF) << 16) | 0; // VIF_MPG addr=0
	}


	
		// DMAcnt com setup de constantes (12 qwords de payload = 48 palavras exatas, alinhado em 16 bytes)
	*vp++ = 0x10000000 | 12;
	*vp++ = 0x00000000;
	*vp++ = 0x13000000;         // VIF_FLUSHA: aguarda VU1 + XGKICK anteriores terminarem
	*vp++ = 0x03000000 | 0x000; // VIF_BASE = 0x000

	*vp++ = 0x02000000 | 0x130; // VIF_OFFSET = 0x130 (double buffer)
	*vp++ = 0x30000000;         // VIF_STROW = 0 (garante W=0 para malhas V3_32 sem ADC)
	*vp++ = 0; *vp++ = 0; *vp++ = 0; *vp++ = 0;
	*vp++ = 0x01000404;         // VIF_STCYCL CL=4, WL=4
	*vp++ = 0x6C008000 | (10 << 16) | 0x3D0; // VIF_UNPACK V4_32, 10 qwords -> 0x3D0

	memcpy(vp, mvp, 64); vp += 16;

	float uvScale = 1.0f;
	uint32 *scan = firstTag + 4;
	uint32 *scanEnd = (uint32*)((uint8*)inst->data + (inst->dataSize > 128 ? 128 : inst->dataSize));
	while(scan < scanEnd){
		if((*scan & 0x6F00000F) == 0x65000001){
			uvScale = 1.0f / 4096.0f;
			break;
		}
		scan++;
	}
	float c0[4] = { 2048.0f, 2048.0f, nearZ, uvScale };
	float c1[4] = { rScale, gScale, bScale, aScale };
	float c2[4] = { lightDir.x, lightDir.y, lightDir.z, 0.0f };
	float c3[4] = { lightCol.red * 128.0f, lightCol.green * 128.0f, lightCol.blue * 128.0f, 0.0f };
	memcpy(vp, c0, 16); vp += 4;
	memcpy(vp, c1, 16); vp += 4;
	memcpy(vp, c2, 16); vp += 4;
	memcpy(vp, c3, 16); vp += 4;
	*(uint64*)vp = gifLo; vp += 2;
	*(uint64*)vp = gifHi; vp += 2;
	float c4[4] = {
		ambCol.red * (matCol.red / 255.0f) * 128.0f,
		ambCol.green * (matCol.green / 255.0f) * 128.0f,
		ambCol.blue * (matCol.blue / 255.0f) * 128.0f,
		0.0f
	};
	memcpy(vp, c4, 16); vp += 4;



	
	// DMAcall -> cadeia nativa do .dff (termina com DMAret)
	*vp++ = 0x50000000;
	*vp++ = (uint32)(uintptr)inst->data;
	*vp++ = 0x00000000;
	*vp++ = 0x00000000;

	// DMAend + destrava PATH3 (VIF_MSKPATH3 mask=0) para o DMA_CHANNEL_GIF voltar a funcionar
	*vp++ = 0x10000000;
	*vp++ = 0x00000000;
	*vp++ = 0x11000000; // VIF_FLUSH
	*vp++ = 0x06000000; // VIF_MSKPATH3 (MASK=0 -> libera PATH3)

	// DMAend
	*vp++ = 0x70000000;
	*vp++ = 0x00000000;
	*vp++ = 0x00000000;
	*vp++ = 0x00000000;
	
	SyncDCache(vif1Packet, vp);
	SyncDCache(inst->data, inst->data + inst->dataSize);
	*(volatile uint32*)0x10003C10 = 1; // VIF1_FBRST: reseta DBF=0 antes da cadeia DMA
	dma_channel_send_chain(DMA_CHANNEL_VIF1, vif1Packet, 0, DMA_FLAG_TRANSFERTAG, 0);
	dma_channel_wait(DMA_CHANNEL_VIF1, 0);
	return true;

}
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

