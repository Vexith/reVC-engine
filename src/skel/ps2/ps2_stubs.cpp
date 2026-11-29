#include <kernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "common.h"
#include "platform.h"
#include "skeleton.h"
#include "main.h"
#include "Pad.h"
#include "DMAudio.h"
#include "Renderer.h"
#include "WorldRender.h"
#include "CustomPipes.h"


// global variables on main.cpp
uint32 gGameState = 0;
uint32 _dwMemAvailPhys = 32 * 1024 * 1024;

// skeleton ps2 functions
RwBool psInitialize(void) { return TRUE; }
void psTerminate(void) {}
RwBool psSelectDevice(void) { return TRUE; }
RwBool psInstallFileSystem(void) { return TRUE; }
RwBool psNativeTextureSupport(void) { return TRUE; }
RwMemoryFunctions *psGetMemoryFunctions(void) { return NULL; }
void psMouseSetPos(RwV2d *pos) {}
RwImage *psGrabScreen(RwCamera *camera) { return NULL; }
const char *_psGetUserFIlesFolder(void) { return "mc0:/"; }

RwUInt32 psTimer(void) {
   return (RwUInt32)(clock() * 1000 / CLOCKS_PER_SEC);
}

RwCamera *psCameraBeginUpdate(RwCamera *camera) {
   return RwCameraBeginUpdate(camera);
}

void psCameraShowRaster(RwCamera *camera) {
   RwCameraShowRaster(camera, NULL, 0);
}

// hack to bypass pc calls
bool CanVideoCardDoDXT(void) { return false; }
void CheckVideoCardCaps(void) {}
void CreateTxdImageForVideoCard(void) {}

// stubs
void CPad::FixPadsAfterSave(void) {}
bool cDMAudio::IsAudioIntialised(void) { return false; }
void cDMAudio::ReacquireDigitalHandle(void) {}

int WorldRender::numBlendInsts = 0;
void WorldRender::AtomicFirstPass(RpAtomic *atomic, int pass) {}
void WorldRender::RenderBlendPass(int pass) {}
bool WorldRender::AtomicFullyTransparent(RpAtomic *atomic, int pass, int alpha) { return false; }

void CustomPipes::CreateVehiclePipe(void) {}
void CustomPipes::DestroyVehiclePipe(void) {}
void CustomPipes::DestroyWorldPipe(void) {}
void CustomPipes::DestroyGlossPipe(void) {}
void CustomPipes::DestroyRimLightPipes(void) {}

// posix stubs
extern "C" {
char *realpath(const char *path, char *resolved_path) {
   if (!resolved_path) resolved_path = (char *)malloc(256);
   if (resolved_path && path) strncpy(resolved_path, path, 255);
   return resolved_path;
}

void flushStream(void) {}
}
