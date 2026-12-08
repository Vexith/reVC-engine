#include <kernel.h>
#include <sifrpc.h>
#include <loadfile.h>
#include <libpad.h>
#include <libmc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "platform.h"
#include "skeleton.h"
#include "main.h"

extern int reVC_main(int argc, char *argv[]);

static char padBuf[256] __attribute__((aligned(64)));

void ps2_init_hardware() {
    SifInitRpc(0);
    SifLoadModule("rom0:SIO2MAN", 0, NULL);
    SifLoadModule("rom0:PADMAN", 0, NULL);
    SifLoadModule("rom0:MCMAN", 0, NULL);
    SifLoadModule("rom0:MCSERV", 0, NULL);
    padInit(0);
    padPortOpen(0, 0, padBuf);
    mcInit(MC_TYPE_MC);
}

int main(int argc, char *argv[]) {
    ps2_init_hardware();
    chdir("host:");
    return reVC_main(argc, argv);
}
