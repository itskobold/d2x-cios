/*
	Custom IOS Module (FAT)

	Emulated SD slot: /dev/sdio/slot0 for a game while nand emulation runs on
	the SD card. The FFS plugin sends the game's open of /dev/sdio/slot0 here
	(iop.c) instead of to /dev/null, so a game that reads its own data from the
	SD (DLC as <index>.bin in private/wii/data) can still do so.

	- The card is read through this module's own SD driver, in turn with the
	  nand emulation's requests (one thread), so the card is never reset or
	  selected behind the emulation's back.
	- The card is reported as write-locked and every write command is refused:
	  the game can't change the card that holds the emulated nand.

	The SDI protocol follows Dolphin's SDIOSlot0 device (dolphin-emu,
	Source/Core/Core/IOS/SDIO/SDIOSlot0.cpp, GPL-2.0-or-later), with the real
	card's CSD and CID.

	A trace of the session goes to 0:/sdemu.log (the SD card's root).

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

#include "fat_wrapper.h"
#include "ff.h"
#include "ipc.h"
#include "mem.h"
#include "sdemu.h"
#include "sdio.h"
#include "syscalls.h"
#include "types.h"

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
	u32  csd[4], cid[4];
	char logBuf[1024];
} sdemu_mem;

/* Variables */
static sdemu_mem *m = NULL;
static u32 status = 0;
static u32 cardReady = 0;
static u32 cardSdhc = 1;
static ipcmessage *eventMsg = NULL;

/* Trace */
static u32 logLen = 0, logLines = 0, logMode = FA_WRITE | FA_CREATE_ALWAYS;
static u32 numReads = 0, numFails = 0;


static void __Log_Flush(void)
{
	s32 fd;

	if (!logLen)
		return;

	fd = FAT_Open("0:/sdemu.log", logMode);
	if (fd >= 0) {
		FAT_Seek(fd, 0, SEEK_END);
		FAT_Write(fd, m->logBuf, logLen);
		FAT_Close(fd);
		logMode = FA_WRITE | FA_OPEN_ALWAYS;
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

/* One line: tag and three values; the first 400 lines, then failures and every 512th read */
static void __Log(const char *tag, u32 a, u32 b, u32 c, u32 always)
{
	if (logLines >= 400 && !always)
		return;

	if (logLen + 48 > sizeof(m->logBuf))
		__Log_Flush();

	__Log_Str(tag);
	__Log_Hex(a);
	__Log_Hex(b);
	__Log_Hex(c);
	__Log_Str("\n");
	logLines++;

	if (!(logLines & 31) || always)
		__Log_Flush();
}


s32 SDEmu_Open(u32 sdMounted)
{
	/* Buffers, once */
	if (!m) {
		m = Mem_Alloc(sizeof(sdemu_mem));
		if (!m)
			return IPC_ENOMEM;
		memset(m, 0, sizeof(sdemu_mem));
	}

	/* Reset slot */
	memset(m->regs, 0, sizeof(m->regs));
	status = 0;

	/* The SD mounted here: get the real card's identity once */
	if (sdMounted && !cardReady)
		cardReady = sdio_GetCardInfo(m->csd, m->cid, &cardSdhc);

	/* No card unless the SD is mounted here */
	if (!sdMounted)
		cardReady = 0;

	__Log("open", sdMounted, cardReady, cardSdhc, 1);

	return SDEMU_FD;
}

void SDEmu_Close(void)
{
	/* Release a pending event */
	if (eventMsg) {
		os_message_queue_ack(eventMsg, EVENT_INVALID);
		eventMsg = NULL;
	}

	__Log("close", numReads, numFails, 0, 1);
}

static u32 __SDEmu_Status(void)
{
	if (!cardReady)
		return 0;

	/* Initialized by the "IOS" (SDv2), as the SDI module of a recent IOS does */
	status |= CARD_INITIALIZED;
	if (cardSdhc)
		status |= CARD_SDHC;

	return status | CARD_INSERTED | CARD_LOCKED;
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

	case SEND_CSD:
		memcpy(resp, m->csd, 16);
		break;

	case ALL_SEND_CID:
	case SEND_CID:
		memcpy(resp, m->cid, 16);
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
		u32 sector = cardSdhc ? req->arg : (req->arg >> 9);

		ret = RET_FAIL;

		/* Whole 512 byte blocks into the transfer buffer */
		if (cardReady && data && req->bsize == 512 && req->blocks &&
		    req->blocks <= (len >> 9) && sdio_ReadSectors(sector, req->blocks, data))
			ret = RET_OK;

		numReads++;
		if (ret != RET_OK)
			numFails++;
		__Log("read", sector, req->blocks, ret, ret != RET_OK || !(numReads & 511));

		resp[0] = 0x900;
		break;
	}

	case WRITE_SINGLE_BLOCK:
	case WRITE_MULTIPLE_BLOCK:
		/* Read-only: the card holds the emulated nand */
		__Log("WRITE", req->arg, req->blocks, 0, 1);
		ret = RET_LOCKED;
		resp[0] = 0x900;
		break;

	case EVENT_REGISTER:
		/* Card already there: answer an insertion event now */
		if (cardReady && req->arg == EVENT_INSERT) {
			ret = EVENT_INSERT;
			break;
		}

		/* Keep the request: answered at unregister or close (no removal while emulating) */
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

	if (req->cmd != READ_SINGLE_BLOCK && req->cmd != READ_MULTIPLE_BLOCK)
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
		u32 reg = inbuf[0];
		u32 val = inbuf[4];

		if (inlen < 20 || reg >= 0x80)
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
			data = (void *)req->addr;
			len  = req->blocks * req->bsize;
			os_sync_before_read(data, len);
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
		__Log("status", __SDEmu_Status(), 0, 0, 0);
		break;

	case IOCTL_GETOCR:
		if (iolen >= 4)
			iobuf[0] = __SDEmu_OCR();
		break;

	default:
		__Log("ioctl?", cmd, inlen, iolen, 0);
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
		__Log("ioctlv?", message->ioctlv.command, inlen, iolen, 0);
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
