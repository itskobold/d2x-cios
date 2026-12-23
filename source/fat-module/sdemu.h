#ifndef _SDEMU_H_
#define _SDEMU_H_

#include "ipc.h"
#include "types.h"

/* Device name, and the handle its opens return (file handles are 32 byte aligned addresses) */
#define DEVICE_SDEMU	"sdemu"
#define SDEMU_FD	1

/* Prototypes */
s32  SDEmu_Open(u32 sdMounted);
void SDEmu_Close(void);
s32  SDEmu_Ioctl(ipcmessage *message, u32 *held);
s32  SDEmu_Ioctlv(ipcmessage *message, u32 *held);

#endif
