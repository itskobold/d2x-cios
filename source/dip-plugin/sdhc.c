
#include "dip_calls.h"
#include "syscalls.h"
#include "types.h"
#include "sdhc.h"

#include <stdio.h>
#include <string.h>

/* IOCTL commands */
#define IOCTL_SDHC_INIT		0x01
#define IOCTL_SDHC_READ		0x02
#define IOCTL_SDHC_WRITE	0x03
#define IOCTL_SDHC_ISINSERTED	0x04

/* Constants */
#define SDHC_SECTOR_SIZE	0x200

/* FAT module: read SD sectors while the SD is mounted there */
#define IOCTL_FAT_READ_SD	0xF6

/* Variables */
static char   fs[] ATTRIBUTE_ALIGN(32) = "/dev/sdio/sdhc";
static char   fatFs[] ATTRIBUTE_ALIGN(32) = "fat";
static ioctlv io_vector[3] ATTRIBUTE_ALIGN(32);
static u32    io_buffer[3] ATTRIBUTE_ALIGN(32);
static s32 fd = -1;
static s32 fatFd = -1;
static u32 sectorSz = SDHC_SECTOR_SIZE;


static bool __sdhc_ReadVia(s32 dev, u32 cmd, u32 sector, u32 numSectors, void *buffer)
{
	u32 cnt;
	s32 ret;

	/* Sector info */
	io_buffer[0] = sector;
	io_buffer[1] = numSectors;

	/* Setup io_vector */
	io_vector[0].data = &io_buffer[0];
	io_vector[0].len  = sizeof(u32);
	io_vector[1].data = &io_buffer[1];
	io_vector[1].len  = sizeof(u32);
	io_vector[2].data = buffer;
	io_vector[2].len  = (sectorSz * numSectors);

	/* Flush cache */
	for (cnt = 0; cnt < 3; cnt++)
		os_sync_after_write(io_vector[cnt].data, io_vector[cnt].len);

	os_sync_after_write(io_vector, sizeof(ioctlv) * 3);

	/* Read data */
	ret = os_ioctlv(dev, cmd, 2, 1, io_vector);
	if (ret < 0)
		return false;

	/* Invalidate cache */
	for (cnt = 0; cnt < 3; cnt++)
		os_sync_before_read(io_vector[cnt].data, io_vector[cnt].len);

	return true;
}

/*
 * The SD mounted by the FAT module (nand emulation on the SD): the FFS plugin
 * then sends any other open of /dev/sdio/slot0 to /dev/null, and a second SD
 * driver would reset the card under the FAT module's, so the sectors are read
 * through the FAT module. A FAT module without IOCTL_FAT_READ_SD, or without
 * the SD, refuses the test read: then /dev/sdio/sdhc as before.
 */
static bool __sdhc_InitFat(void)
{
	void *probe;
	bool  ok = false;

	fatFd = os_open(fatFs, 0);
	if (fatFd < 0)
		return false;

	probe = DI_Alloc(SDHC_SECTOR_SIZE, 32);
	if (probe) {
		ok = __sdhc_ReadVia(fatFd, IOCTL_FAT_READ_SD, 0, 1, probe);
		DI_Free(probe);
	}

	if (!ok) {
		os_close(fatFd);
		fatFd = -1;
	}

	return ok;
}


bool sdhc_Init(void)
{
	//s32 ret;

	/* Already open */
	if (fd >= 0 || fatFd >= 0)
		return true;

	sectorSz = SDHC_SECTOR_SIZE;

	/* SD mounted by the FAT module */
	if (__sdhc_InitFat())
		return true;

	/* Open USB device */
	fd = os_open(fs, 1);
	if (fd < 0)
		return false;

	/* Initialize USB storage */
	os_ioctlv(fd, IOCTL_SDHC_INIT, 0, 0, NULL);

	sectorSz = SDHC_SECTOR_SIZE;

	return true;
}


bool sdhc_Read(u32 sector, u32 numSectors, void *buffer)
{
	/* Through the FAT module */
	if (fatFd >= 0)
		return __sdhc_ReadVia(fatFd, IOCTL_FAT_READ_SD, sector, numSectors, buffer);

	/* Device not opened */
	if (fd < 0)
		return false;

	return __sdhc_ReadVia(fd, IOCTL_SDHC_READ, sector, numSectors, buffer);
}


bool sdhc_Shutdown(void)
{
	if (fatFd >= 0) {
		os_close(fatFd);
		fatFd = -1;
	}
	if (fd >= 0) {
		/* Close USB device */
		os_close(fd);
		/* Remove descriptor */
		fd = -1;
	}
	return true;
}


