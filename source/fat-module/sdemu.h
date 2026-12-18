#ifndef _SDEMU_H_
#define _SDEMU_H_

#include "ipc.h"
#include "types.h"

/* Device name, and the handle its opens return (file handles are 32 byte aligned addresses, the module's own is 0) */
#define DEVICE_SDEMU	"sdemu"
#define SDEMU_FD	1

/* Most fragments an image may have */
#define SDEMU_MAXFRAGS	512

/* Image flags */
#define SDEMU_WRITABLE	0x1

/* One run of the image: card sectors [offset, offset+count) are drive sectors [sector, sector+count) */
typedef struct {
	u32 offset;
	u32 sector;
	u32 count;
} sdemu_frag;

/* Prototypes */
s32  SDEmu_SetImage(u32 flags, u32 sectors, const sdemu_frag *frags, u32 numFrags, const char *logPath);
s32  SDEmu_Open(void);
void SDEmu_Close(void);
s32  SDEmu_Ioctl(ipcmessage *message, u32 *held);
s32  SDEmu_Ioctlv(ipcmessage *message, u32 *held);

#endif
