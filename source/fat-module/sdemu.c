/*
	Custom IOS Module (FAT)

	Virtual SD card: /dev/sdio/slot0 for a game while nand emulation runs on
	the USB drive. The FFS plugin sends the game's opens of /dev/sdio/slot0 here
	(iop.c, MODE_SDIMAGE), and the card's sectors are read and written in an
	image on the USB drive instead of the real card. Games that read their DLC
	from the SD (<index>.bin in private/wii/data) then see an ordinary SDHC card.

	- The loader gives the image as a list of runs of drive sectors (the
	  fragments of its files, IOCTL_FAT_SDIMAGE), the way it gives a game's
	  fragments to the DIP. Only sectors inside the image are ever accessed:
	  the drive's file system isn't touched, apart from the log.
	- Requests are served by this module's thread, in turn with the nand
	  emulation's, through the same USB driver.
	- The card is write-locked unless the loader asks for writes.

	The SDI protocol follows Dolphin's SDIOSlot0 device (dolphin-emu,
	Source/Core/Core/IOS/SDIO/SDIOSlot0.cpp, GPL-2.0-or-later): command replies,
	the SDHC CSD and the CID.

	A trace of the session goes to the log path the loader gives (on the USB drive).

	This program is free software; you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation; either version 2 of the License, or
	(at your option) any later version.

	This program is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.
*/

#include <stdio.h>
#include <string.h>

#include "diskio.h"
#include "fat_wrapper.h"
#include "ff.h"
#include "ipc.h"
#include "mem.h"
#include "sdemu.h"
#include "syscalls.h"
#include "types.h"

/* USB drive (diskio.c) */
#define DRIVE_EHCI		1

/* Sectors per drive transfer (disk_read/disk_write take a byte count) */
#define CHUNK_SECTORS		128
#define CHUNK_UNALIGNED		16

/* SDI ioctls */
#define IOCTL_WRITEHCR		0x01
#define IOCTL_READHCR		0x02
#define IOCTL_RESETCARD		0x04
#define IOCTL_SETCLK		0x06
#define IOCTL_SENDCMD		0x07
#define IOCTL_GETSTATUS		0x0B
#define IOCTL_GETOCR		0x0C

/* Host controller registers */
#define HCR_CLOCKCONTROL	0x2C
#define HCR_SOFTWARERESET	0x2F

/* Command results */
#define RET_OK			0
#define RET_FAIL		1
#define RET_LOCKED		-10

/* Status */
#define CARD_INSERTED		0x1
#define CARD_LOCKED		0x4
#define CARD_INITIALIZED	0x10000
#define CARD_SDHC		0x100000

/* Commands */
#define GO_IDLE_STATE		0x00
#define ALL_SEND_CID		0x02
#define SEND_RELATIVE_ADDR	0x03
#define ACMD_SETBUSWIDTH	0x06
#define SELECT_CARD		0x07
#define SEND_IF_COND		0x08
#define SEND_CSD		0x09
#define SEND_CID		0x0A
#define SET_BLOCKLEN		0x10
#define READ_SINGLE_BLOCK	0x11
#define READ_MULTIPLE_BLOCK	0x12
#define WRITE_SINGLE_BLOCK	0x18
#define WRITE_MULTIPLE_BLOCK	0x19
#define ACMD_SENDOPCOND		0x29
#define APP_CMD_NEXT		0x37
#define EVENT_REGISTER		0x40
#define EVENT_UNREGISTER	0x41

/* Events */
#define EVENT_INSERT		1
#define EVENT_INVALID		0xc210000

/* SDI command request */
typedef struct {
	u32 cmd;
	u32 type;
	u32 resp;
	u32 arg;
	u32 blocks;
	u32 bsize;
	u32 addr;
	u32 isdma;
	u32 pad0;
} sdreq;

/* Buffers, from the heap: the module's data must end below 0x137DB000 (Friivolution uses the memory above) */
typedef struct {
	u32  regs[0x80];
	char logPath[128];
	char logBuf[1024];
} sdemu_mem;

/* Variables */
static sdemu_mem  *m = NULL;
static sdemu_frag *frags = NULL;
static u32 numFrags = 0;
static u32 cardSectors = 0;
static u32 cardSdhc = 0;
static u32 cardWritable = 0;
static u32 status = 0;
static ipcmessage *eventMsg = NULL;

/* Trace */
static u32 logLen = 0, logLines = 0, logMode = FA_WRITE | FA_CREATE_ALWAYS;
static u32 numReads = 0, numWrites = 0, numFails = 0;


static void __Log_Flush(void)
{
	s32 fd;

	if (!logLen)
		return;

	if (m->logPath[0]) {
		fd = FAT_Open(m->logPath, logMode);
		if (fd >= 0) {
			FAT_Seek(fd, 0, SEEK_END);
			FAT_Write(fd, m->logBuf, logLen);
			FAT_Close(fd);
			logMode = FA_WRITE | FA_OPEN_ALWAYS;
		}
	}
	logLen = 0;
}

static void __Log_Str(const char *s)
{
	while (*s && logLen < sizeof(m->logBuf))
		m->logBuf[logLen++] = *s++;
}

static void __Log_Hex(u32 v)
{
	s32 i;

	if (logLen + 9 > sizeof(m->logBuf))
		return;

	m->logBuf[logLen++] = ' ';
	for (i = 28; i >= 0; i -= 4)
		m->logBuf[logLen++] = "0123456789abcdef"[(v >> i) & 0xF];
}

/* One line: tag and three values; the first 400 lines, then the ones marked always */
static void __Log(const char *tag, u32 a, u32 b, u32 c, u32 always)
{
	if (!m || (logLines >= 400 && !always))
		return;

	if (logLen + 48 > sizeof(m->logBuf))
		__Log_Flush();

	__Log_Str(tag);
	__Log_Hex(a);
	__Log_Hex(b);
	__Log_Hex(c);
	__Log_Str("\n");
	logLines++;

	if (!(logLines & 15) || always)
		__Log_Flush();
}


s32 SDEmu_SetImage(u32 flags, u32 sectors, const sdemu_frag *list, u32 num, const char *logPath)
{
	u32 i, next = 0;

	/* Buffers, once */
	if (!m) {
		m = Mem_Alloc(sizeof(sdemu_mem));
		if (!m)
			return IPC_ENOMEM;
		memset(m, 0, sizeof(sdemu_mem));
	}

	/* Drop the previous image */
	if (frags) {
		Mem_Free(frags);
		frags = NULL;
	}
	numFrags    = 0;
	cardSectors = 0;
	cardSdhc    = 0;

	/* SDSC (< 4 GB: <= 2 GB in 512 KB units, 2-4 GB in 1 MB units) or SDHC (>= 4 GB, 512 KB units) */
	if (!list || !num || num > SDEMU_MAXFRAGS || sectors < 0x8000 || (sectors & 1023))
		return IPC_EINVAL;
	if (sectors > 0x400000 && sectors < 0x800000 && (sectors & 2047))
		return IPC_EINVAL;

	/* The runs must cover the card in order, with no gap and no overlap */
	for (i = 0; i < num; i++) {
		if (list[i].offset != next || !list[i].count || list[i].count > sectors - next ||
		    list[i].sector + list[i].count < list[i].sector)
			return IPC_EINVAL;
		next += list[i].count;
	}
	if (next != sectors)
		return IPC_EINVAL;

	/* Keep the runs */
	frags = Mem_Alloc(num * sizeof(sdemu_frag));
	if (!frags)
		return IPC_ENOMEM;
	memcpy(frags, list, num * sizeof(sdemu_frag));

	numFrags     = num;
	cardSectors  = sectors;
	cardSdhc     = (sectors >= 0x800000) ? 1 : 0;
	cardWritable = (flags & SDEMU_WRITABLE) != 0;

	/* Log path (a fresh log for each image) */
	m->logPath[0] = '\0';
	if (logPath && strnlen(logPath, sizeof(m->logPath)) < sizeof(m->logPath))
		strcpy(m->logPath, logPath);
	logMode  = FA_WRITE | FA_CREATE_ALWAYS;
	logLines = numReads = numWrites = numFails = 0;

	__Log("image", sectors, num, cardWritable, 1);
	__Log("frag0", frags[0].sector, frags[0].count, 0, 1);

	return 0;
}

s32 SDEmu_Open(void)
{
	/* No image: the open fails, as with no slot */
	if (!cardSectors)
		return IPC_ENOENT;

	/* Reset slot */
	memset(m->regs, 0, sizeof(m->regs));
	status = 0;

	__Log("open", cardSectors, cardWritable, 0, 1);

	return SDEMU_FD;
}

void SDEmu_Close(void)
{
	/* Release a pending event */
	if (eventMsg) {
		os_message_queue_ack(eventMsg, EVENT_INVALID);
		eventMsg = NULL;
	}

	__Log("close", numReads, numWrites, numFails, 1);
}

static u32 __SDEmu_Status(void)
{
	if (!cardSectors)
		return 0;

	/* Initialized by the "IOS", advertising SDHC only for > 2 GB images */
	status |= CARD_INITIALIZED | (cardSdhc ? CARD_SDHC : 0);

	return status | CARD_INSERTED | (cardWritable ? 0 : CARD_LOCKED);
}

static u32 __SDEmu_OCR(void)
{
	u32 ocr = 0x00ff8000;

	if (status & CARD_INITIALIZED)
		ocr |= 0x80000000;
	if (status & CARD_SDHC)
		ocr |= 0x40000000;

	return ocr;
}

/* Card sectors [sector, sector+count) from or to buffer, run by run */
static s32 __SDEmu_Transfer(u32 sector, u32 count, u8 *buffer, u32 write)
{
	u32 i = 0;

	if (sector >= cardSectors || count > cardSectors - sector)
		return 0;

	while (count) {
		u32 lba, n;
		DRESULT res;

		/* The run holding this sector (runs are in order) */
		while (i < numFrags && frags[i].offset + frags[i].count <= sector)
			i++;
		if (i >= numFrags || frags[i].offset > sector)
			return 0;

		lba = frags[i].sector + (sector - frags[i].offset);
		n   = frags[i].offset + frags[i].count - sector;
		if (n > count)
			n = count;
		if (n > CHUNK_SECTORS)
			n = CHUNK_SECTORS;

		if (write) {
			/* Bounce through FAT-module heap so os_ioctlv(..., USB_IOCTL_UMS_WRITE_SECTORS)
			   never passes a raw PPC buffer pointer directly to EHCI */
			u8 *bounce;
			if (n > CHUNK_UNALIGNED)
				n = CHUNK_UNALIGNED;
			bounce = Mem_Alloc(n << 9);
			if (!bounce)
				return 0;
			memcpy(bounce, buffer, n << 9);
			res = disk_write(DRIVE_EHCI, bounce, lba, n);
			Mem_Free(bounce);
		} else {
			/* An unaligned buffer goes through a bounce buffer from the heap (diskio.c): keep it small */
			if (((u32)buffer & 31) && n > CHUNK_UNALIGNED)
				n = CHUNK_UNALIGNED;
			res = disk_read(DRIVE_EHCI, buffer, lba, n);
		}
		if (res != RES_OK)
			return 0;

		sector += n;
		count  -= n;
		buffer += n << 9;
	}

	return 1;
}

/* One command; data is the transfer buffer (len bytes) or NULL, resp the 16 byte reply */
static s32 __SDEmu_Command(ipcmessage *message, sdreq *req, void *data, u32 len, u32 *resp, u32 *held)
{
	s32 ret = RET_OK;

	switch (req->cmd) {
	case GO_IDLE_STATE:
		resp[0] = 0;
		break;

	case SEND_RELATIVE_ADDR:
		resp[0] = 0x9f62;
		break;

	case SELECT_CARD:
		resp[0] = (req->arg >> 16) ? 0x700 : 0x900;
		break;

	case SEND_IF_COND:
		status |= CARD_INITIALIZED;
		resp[0] = req->arg;
		break;

	case SEND_CSD: {
		if (cardSdhc) {
			/* SDv2 CSD (SDHC, >= 4 GB): C_SIZE = size / 512 KB - 1 */
			u32 cSize = (cardSectors >> 10) - 1;
			resp[3] = 0x00400e00;
			resp[2] = 0x5a5f5900;
			resp[1] = 0x0000007f | (cSize << 8);
			resp[0] = 0x800a4000;
		} else if (cardSectors > 0x400000) {
			/* SDv1.1 CSD (SDSC 2-4 GB): READ_BL_LEN=11 (2048 B), C_SIZE_MULT=7 (x512) -> 1 MB units */
			u32 cSize = (cardSectors >> 11) - 1;
			resp[3] = 0x00002600;
			resp[2] = 0x325b5b80 | ((cSize >> 10) & 3);
			resp[1] = ((cSize & 0x3ff) << 22) | 0x0005afff;
			resp[0] = 0x800ac000;
		} else {
			/* SDv1 CSD (SDSC <= 2 GB): READ_BL_LEN=10 (1024 B), C_SIZE_MULT=7 (x512) -> 512 KB units */
			u32 cSize = (cardSectors >> 10) - 1;
			resp[3] = 0x00002600;
			resp[2] = 0x325b5a80 | ((cSize >> 10) & 3);
			resp[1] = ((cSize & 0x3ff) << 22) | 0x0005afff;
			resp[0] = 0x800a8000;
		}
		break;
	}

	case ALL_SEND_CID:
	case SEND_CID:
		resp[3] = 0x00D0444F;
		resp[2] = 0x4C504849;
		resp[1] = 0x4E430403;
		resp[0] = 0xAC68006B;
		break;

	case SET_BLOCKLEN:
		resp[0] = 0x900;
		break;

	case APP_CMD_NEXT:
	case ACMD_SETBUSWIDTH:
		resp[0] = 0x920;
		break;

	case ACMD_SENDOPCOND:
		resp[0] = __SDEmu_OCR();
		break;

	case READ_SINGLE_BLOCK:
	case READ_MULTIPLE_BLOCK: {
		/* Sector addressed (SDHC) or byte addressed (SDSC) */
		u32 sector = cardSdhc ? req->arg : ((req->arg & 511) ? cardSectors : (req->arg >> 9));

		ret = RET_FAIL;

		/* Whole 512 byte blocks into the transfer buffer */
		if (data && req->bsize == 512 && req->blocks && req->blocks <= (len >> 9) &&
		    __SDEmu_Transfer(sector, req->blocks, data, 0))
			ret = RET_OK;

		/* Flush cache */
		if (data && len)
			os_sync_after_write(data, len);

		numReads++;
		if (ret != RET_OK) {
			numFails++;
			__Log("read", sector, req->blocks, ret, 1);
		}

		resp[0] = 0x900;
		break;
	}

	case WRITE_SINGLE_BLOCK:
	case WRITE_MULTIPLE_BLOCK: {
		u32 sector = cardSdhc ? req->arg : ((req->arg & 511) ? cardSectors : (req->arg >> 9));
		u32 addr = (u32)data;

		if (!cardWritable)
			ret = RET_LOCKED;
		else {
			u32 valid = (addr < 0x01800000) || (addr >= 0x10000000 && addr < 0x14000000);
			ret = RET_FAIL;

			/* Invalidate cache */
			if (data && valid && len)
				os_sync_before_read(data, len);

			if (data && valid && req->bsize == 512 && req->blocks && req->blocks <= (len >> 9) &&
			    __SDEmu_Transfer(sector, req->blocks, data, 1))
				ret = RET_OK;
		}

		numWrites++;
		if (ret != RET_OK) {
			numFails++;
			__Log("write", sector, req->blocks, ret, 1);
		}

		resp[0] = 0x900;
		break;
	}

	case EVENT_REGISTER:
		/* Card already there: answer an insertion event now */
		if (req->arg == EVENT_INSERT) {
			ret = EVENT_INSERT;
			break;
		}

		/* Keep the request (a removal): answered at unregister or close */
		if (eventMsg)
			os_message_queue_ack(eventMsg, EVENT_INVALID);
		eventMsg = message;
		*held = 1;
		break;

	case EVENT_UNREGISTER:
		if (!eventMsg)
			return IPC_EINVAL;
		os_message_queue_ack(eventMsg, EVENT_INVALID);
		eventMsg = NULL;
		break;

	default:
		/* Not used by games: no reply data */
		break;
	}

	if (req->cmd != READ_SINGLE_BLOCK && req->cmd != READ_MULTIPLE_BLOCK &&
	    req->cmd != WRITE_SINGLE_BLOCK && req->cmd != WRITE_MULTIPLE_BLOCK)
		__Log("cmd", req->cmd, req->arg, ret, 0);

	return ret;
}

s32 SDEmu_Ioctl(ipcmessage *message, u32 *held)
{
	u32 *inbuf = message->ioctl.buffer_in;
	u32 *iobuf = message->ioctl.buffer_io;
	u32  inlen = message->ioctl.length_in;
	u32  iolen = message->ioctl.length_io;
	u32  cmd   = message->ioctl.command;
	s32  ret   = 0;

	/* Invalidate cache */
	os_sync_before_read(inbuf, inlen);

	if (iobuf && iolen)
		memset(iobuf, 0, iolen);

	switch (cmd) {
	case IOCTL_WRITEHCR: {
		u32 reg, val;

		if (inlen < 20)
			break;

		reg = inbuf[0];
		val = inbuf[4];
		if (reg >= 0x80)
			break;

		if (reg == HCR_CLOCKCONTROL && (val & 1))
			m->regs[reg] = val | 2;
		else if (reg == HCR_SOFTWARERESET && val)
			m->regs[reg] = 0;
		else
			m->regs[reg] = val;
		break;
	}

	case IOCTL_READHCR:
		if (inlen >= 4 && inbuf[0] < 0x80 && iolen >= 4)
			iobuf[0] = m->regs[inbuf[0]];
		break;

	case IOCTL_RESETCARD:
		if (iolen >= 4)
			iobuf[0] = status;
		break;

	case IOCTL_SETCLK:
		break;

	case IOCTL_SENDCMD: {
		sdreq *req = (sdreq *)inbuf;
		u32    resp[4] = { 0, 0, 0, 0 };
		void  *data = NULL;
		u32    len  = 0;

		if (inlen < sizeof(sdreq))
			return IPC_EINVAL;

		/* A transfer by DMA address */
		if (req->isdma && req->addr) {
			u32 addr = req->addr;
			if ((addr & 0x80000000) != 0)
				addr &= 0x1FFFFFFF;
			data = (void *)addr;
			len  = req->blocks * req->bsize;
		}

		ret = __SDEmu_Command(message, req, data, len, resp, held);
		if (*held)
			return 0;

		if (iolen >= 16)
			memcpy(iobuf, resp, 16);

		/* Event answers go back as the result, everything else as success */
		if (req->cmd != EVENT_REGISTER && req->cmd != EVENT_UNREGISTER)
			ret = 0;
		break;
	}

	case IOCTL_GETSTATUS:
		if (iolen >= 4)
			iobuf[0] = __SDEmu_Status();
		if (logLines < 12)
			__Log("status", __SDEmu_Status(), 0, 0, 0);
		break;

	case IOCTL_GETOCR:
		if (iolen >= 4)
			iobuf[0] = __SDEmu_OCR();
		break;

	default:
		__Log("ioctl?", cmd, inlen, iolen, 1);
		break;
	}

	/* Flush cache */
	if (iobuf && iolen)
		os_sync_after_write(iobuf, iolen);

	return ret;
}

s32 SDEmu_Ioctlv(ipcmessage *message, u32 *held)
{
	ioctlv *vector = message->ioctlv.vector;
	u32     inlen  = message->ioctlv.num_in;
	u32     iolen  = message->ioctlv.num_io;
	u32     resp[4] = { 0, 0, 0, 0 };
	sdreq  *req;
	s32     ret;

	/* Send command: request and transfer buffer in, reply out */
	if (message->ioctlv.command != IOCTL_SENDCMD || inlen != 2 || iolen != 1 ||
	    vector[0].len < sizeof(sdreq)) {
		__Log("ioctlv?", message->ioctlv.command, inlen, iolen, 1);
		return IPC_EINVAL;
	}

	/* Invalidate cache */
	InvalidateVector(vector, inlen, iolen);

	req = (sdreq *)vector[0].data;

	ret = __SDEmu_Command(message, req, vector[1].data, vector[1].len, resp, held);
	if (*held)
		return 0;

	/* Reply */
	if (vector[2].data && vector[2].len >= 16) {
		memset(vector[2].data, 0, vector[2].len);
		memcpy(vector[2].data, resp, 16);
	}

	/* Flush cache */
	FlushVector(vector, inlen, iolen);

	return ret;
}
