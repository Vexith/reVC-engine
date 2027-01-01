#include "config.h"
#ifdef GTA_PS2
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <sifcmd.h>
#include <sifrpc.h>
#include <libcdvd.h>
#include <kernel.h>


typedef int int32;
typedef unsigned int uint32;
#define VALIDATE_SIZE(struc, size)

#include "CdStream.h"
bool flushStream[MAX_CDCHANNELS];

static unsigned int gRpcOut[16] __attribute__((aligned(64)));
static unsigned int gRpcIn[16]  __attribute__((aligned(64)));
static SifRpcClientData_t gCdClient;

static bool gUseIsoIrx = false;
static int gHostImgFd = -1;
static uint32 gIsoImgLsn = 0;
static uint32 gIsoImgSectors = 0;
static uint32 gLastPosn = 0;
static char gImgName[64] = "MODELS\\GTA3.IMG";

void CdStreamInit(int32 n)
{
    sceSifInitRpc(0);
    sceCdInit(SCECdINoD);

    sceCdlFILE fp;
    if (sceCdSearchFile(&fp, "\\MODELS\\GTA3.IMG;1")) {
        gUseIsoIrx = true;
        gIsoImgLsn = fp.lsn;
        gIsoImgSectors = (fp.size + 2047) / 2048;

        while (1) {
            sceSifBindRpc(&gCdClient, 0x65686577, 0);
            if (gCdClient.server != NULL) break;
            for (volatile int i = 0; i < 10000; i++);
        }
        gRpcIn[0] = n;
        sceSifCallRpc(&gCdClient, 0, 0, gRpcIn, 16, NULL, 0, NULL, NULL);
    } else {
        gUseIsoIrx = false;
        gHostImgFd = open("host:MODELS/GTA3.IMG", O_RDONLY);
        if (gHostImgFd < 0)
            gHostImgFd = open("host:models/gta3.img", O_RDONLY);
        if (gHostImgFd >= 0) {
            off_t sz = lseek(gHostImgFd, 0, SEEK_END);
            gIsoImgSectors = (uint32)((sz + 2047) / 2048);
            lseek(gHostImgFd, 0, SEEK_SET);
        }
    }
}

int32 CdStreamRead(int32 chan, void *buf, uint32 off, uint32 size)
{
    gLastPosn = off + size;
    if (gUseIsoIrx) {
        SyncDCache(buf, (char *)buf + size * 2048);
        gRpcIn[0] = chan;
        gRpcIn[1] = (unsigned int)buf;
        gRpcIn[2] = gIsoImgLsn + off;
        gRpcIn[3] = size;
        sceSifCallRpc(&gCdClient, 1, 0, gRpcIn, 16, gRpcOut, 16, NULL, NULL);
        return gRpcOut[0];
    }
    if (gHostImgFd >= 0) {
        lseek(gHostImgFd, (off_t)off * 2048, SEEK_SET);
        read(gHostImgFd, buf, size * 2048);
        return STREAM_SUCCESS;
    }
    return STREAM_NONE;
}

int32 CdStreamGetStatus(int32 chan)
{
    if (gUseIsoIrx) {
        gRpcIn[0] = chan;
        sceSifCallRpc(&gCdClient, 2, 0, gRpcIn, 16, gRpcOut, 16, NULL, NULL);
        return gRpcOut[0];
    }
    return STREAM_NONE;
}

int32 CdStreamGetLastPosn(void)
{
    if (gUseIsoIrx) {
        sceSifCallRpc(&gCdClient, 4, 0, gRpcIn, 0, gRpcOut, 16, NULL, NULL);
        return gRpcOut[0];
    }
    return gLastPosn;
}

int32 CdStreamSync(int32 chan)
{
    if (gUseIsoIrx) {
        gRpcIn[0] = chan;
        sceSifCallRpc(&gCdClient, 3, 0, gRpcIn, 16, gRpcOut, 16, NULL, NULL);
        return gRpcOut[0];
    }
    return STREAM_NONE;
}

bool CdStreamAddImage(char const *path) {
    int fd = open("host:MODELS/TXD.IMG", O_RDONLY);
    if (fd < 0) fd = open("host:models/txd.img", O_RDONLY);
    if (fd < 0) return false;
    close(fd);
    strncpy(gImgName, path, 63);
    return true;
}

char *CdStreamGetImageName(int32 cd) { return cd == 0 ? gImgName : NULL; }
int32 CdStreamGetNumImages(void) { return 1; }
uint32 GetGTA3ImgSize(void) { return gIsoImgSectors * 2048; }
void CdStreamRemoveImages(void) { if (gHostImgFd >= 0) { close(gHostImgFd); gHostImgFd = -1; } }
void CdStreamShutdown(void) { CdStreamRemoveImages(); }
#endif

