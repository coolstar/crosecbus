#ifndef __COMM_HOST_H__
#define __COMM_HOST_H__

#include "ec_commands.h"

/* ec_command return value for non-success result from EC */
#define EECRESULT 1000

typedef struct lpc_driver_ops {
	int(*read)(unsigned int offset, unsigned int length, UINT8* dest);
	int(*write)(unsigned int offset, unsigned int length, const UINT8* dest);
} lpc_driver_ops;

extern UINT32 ec_max_outsize, ec_max_insize;

extern lpc_driver_ops ec_lpc_ops;

extern int (*ec_command_proto)(UINT16 command, UINT8 version,
	const void* outdata, int outsize, /* to EC */
	void* indata, int insize);        /* from EC */

/**
 * Return the content of the EC information area mapped as "memory".
 * The offsets are defined by the EC_MEMMAP_ constants. Returns the number
 * of bytes read, or negative on error. Specifying bytes=0 will read a
 * string (always including the trailing '\0').
 */
extern int (*ec_readmem)(int offset, int bytes, void* dest);

/* Bumped when a response was lost after the EC may have run the command; the
 * MKBP handler resyncs the key matrix when it moves. */
extern volatile LONG ec_xfer_uncertain;

/* SPI transport (comm-spi.c). comm_init_spi opens the SPB connection and installs
 * the SPI host-command ops; comm_release_spi closes it. Available on all arches. */
NTSTATUS comm_init_spi(WDFDEVICE Device, LARGE_INTEGER ConnectionId);
VOID comm_release_spi(void);

#endif