#include <kernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <ctime>
#include <dma.h>
#include <gs_psm.h>
#include <graph.h>
#include <draw.h>

#include "common.h"
#include "platform.h"
#include "skeleton.h"
#include "main.h"
#include "Pad.h"
#include "DMAudio.h"
#include "Renderer.h"
#include "World.h"
#include "custompipes.h"


// global variables on main.cpp
uint32 gGameState = 0;
uint32 _dwMemAvailPhys = 32 * 1024 * 1024;

// skeleton ps2 functions
RwBool psInitialize(void) { return TRUE; }
void psTerminate(void) {}
RwBool psInstallFileSystem(void) { return TRUE; }
RwBool psNativeTextureSupport(void) { return TRUE; }
RwMemoryFunctions *psGetMemoryFunctions(void) { return NULL; }
void psMouseSetPos(RwV2d *pos) {}
RwBool AttachInputDevices(void) { return TRUE; }
RwImage *psGrabScreen(RwCamera *camera) { return NULL; }
const char *_psGetUserFilesFolder(void) { return "mc0:/"; }


static framebuffer_t fb;
static zbuffer_t zb;

RwBool psSelectDevice(void) { 
   RsGlobal.maximumWidth = 640;
   RsGlobal.maximumHeight = 448;
   
   dma_channel_initialize(DMA_CHANNEL_GIF, NULL, 0);
   dma_channel_fast_waits(DMA_CHANNEL_GIF);
   
   fb.width = 640;
   fb.height = 448;
   fb.mask = 0;
   fb.psm = GS_PSM_32;
   fb.address = graph_vram_allocate(fb.width, fb.height, fb.psm, GRAPH_ALIGN_PAGE);
   
   zb.enable = DRAW_ENABLE;
   zb.mask = 0;
   zb.method = ZTEST_METHOD_GREATER_EQUAL;
   zb.zsm = GS_PSM_32;
   zb.address = graph_vram_allocate(fb.width, fb.height, zb.zsm, GRAPH_ALIGN_PAGE);
   
   graph_initialize(fb.address, fb.width, fb.height, fb.psm, 0, 0);
   graph_set_framebuffer_filtered(fb.address, fb.width, fb.psm, 0, 0);
   graph_enable_output();
   
   RwEngineSetSubSystem(0);
   RwEngineSetVideoMode(0);
   return TRUE;
}


double psTimer(void) {
   return (double)(clock() * 1000 / CLOCKS_PER_SEC);
}

RwBool psCameraBeginUpdate(RwCamera *camera) {
   return RwCameraBeginUpdate(camera) != NULL;
}

void psCameraShowRaster(RwCamera *camera) {
   graph_wait_vsync();
   RwCameraShowRaster(camera, NULL, 0);
}

// hack to bypass pc calls
bool CanVideoCardDoDXT(void) { return false; }
void CheckVideoCardCaps(void) {}
void CreateTxdImageForVideoCard(void) {}

// stubs
void CPad::FixPadsAfterSave(void) {}
bool8 cDMAudio::IsAudioInitialised(void) { return false; }
void cDMAudio::ReleaseDigitalHandle(void) {}
void cDMAudio::ReacquireDigitalHandle(void) {}

namespace WorldRender {
   int numBlendInsts[3] = {0, 0, 0};
   void AtomicFirstPass(RpAtomic *atomic, int pass) {}
   void RenderBlendPass(int pass) {}
   void AtomicFullyTransparent(RpAtomic *atomic, int pass, int fadeAlpha) {}
}

namespace CustomPipes {
   void CreateVehiclePipe(void) {}
   void DestroyVehiclePipe(void) {}
   void DestroyWorldPipe(void) {}
   void DestroyGlossPipe(void) {}
   void DestroyRimLightPipes(void) {}
   void CreateWorldPipe(void) {}
   void CreateGlossPipe(void) {}
   void CreateRimLightPipes(void) {}
}

// posix stubs
extern "C" {
char *realpath(const char *path, char *resolved_path) {
   if (!resolved_path) resolved_path = (char *)malloc(256);
   if (resolved_path && path) strncpy(resolved_path, path, 255);
   return resolved_path;
}
}

rw::Raster*
RwRasterSubRaster(rw::Raster *subRaster, rw::Raster *raster, rw::Rect *rect)
{
	if (!subRaster || !raster || !rect) return nil;
	*subRaster = *raster;
	subRaster->parent = raster;
	subRaster->offsetX = rect->x;
	subRaster->offsetY = rect->y;
	subRaster->width = rect->w;
	subRaster->height = rect->h;
	return subRaster;
}

