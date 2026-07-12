/*
 * Chromium OS EC — SPI interface (SPB peripheral) for crosecbus.
 *
 * Talks to the EC over a Windows SPB controller (e.g. the MediaTek MT65xx SpbCx
 * driver on ARM). Implements the v3 host-command packet protocol over SPI:
 *   lock the controller, write the request packet, clock/scan for the EC's
 *   0xEC frame-start byte, read the response header+data, verify, unlock.
 * Mirrors the cros_ec_spi protocol (coreboot/depthcharge, ChromiumOS
 * cros_ec_pkt_xfer_spi) and was validated end-to-end against the MT8192 EC.
 */

#define DESCRIPTOR_DEF
#include "driver.h"
#pragma warning(disable:4005)
#pragma warning(disable:4083)
#include <stdint.h>
#include <spb.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "comm-host.h"

#define bool int

/* --- cros_ec SPI framing --- */
#define EC_SPI_FRAME_START   0xEC   /* EC starts the response after this byte */
#define EC_SPI_PAST_END      0xED
#define EC_SPI_RX_BAD_DATA   0xFB
#define EC_SPI_NOT_READY     0xFC
#define EC_SPI_PREAMBLE_PAD  64u    /* headroom for wait-state bytes before 0xEC */
#define EC_SPI_RX_CHUNK      64     /* bytes clocked per read while waiting for the frame */
#define EC_SPI_RX_MAX        1024   /* max bytes to clock before giving up on the frame */

static ULONG CrosEcBusDebugLevel = 100;
static ULONG CrosEcBusDebugCatagories = DBG_INIT || DBG_PNP || DBG_IOCTL;

/* The opened SPB controller connection (single EC on the bus). */
static WDFIOTARGET g_SpbTarget = NULL;

/* cros_ec_spi requires CS to stay deasserted for a minimum cooldown between
 * transactions (depthcharge CrosEcSpiBus: CsCooldownUs = 200). Start a new
 * transaction sooner and the EC is not ready, rejects the request, and streams
 * EC_SPI_RX_BAD_DATA (0xFB) -- which storms when the MKBP interrupt handler
 * fires host commands back-to-back. Track the last CS-deassert time and stall
 * to honor the cooldown. (LPC has no such timing requirement, hence x86 is fine.) */
#define EC_SPI_CS_COOLDOWN_US 200
static LARGE_INTEGER g_PerfFreq;     /* perf-counter ticks/sec (0 until init) */
static LARGE_INTEGER g_LastXferEnd;  /* perf counter at the last CS deassert */

/* Retry a transaction when the EC didn't cleanly receive the request or we
 * didn't get a framed response (EC_SPI_RX_BAD_DATA / NOT_READY / no frame
 * start). Per Linux cros_ec_spi these are transient and safe to retry — e.g.
 * the first transaction after the EC has been idle can mis-sample the leading
 * byte ("the AP is too slow to clock out data after asserting CS"). Linux's
 * proto layer retries up to EC_COMMAND_RETRIES (50); we retry at the transport,
 * honoring the CS cooldown before each attempt. */
#define EC_SPI_CMD_RETRIES 4

/* ---- SPB target primitives (synchronous; callers are at PASSIVE_LEVEL) ---- */

static NTSTATUS SpbLock(void)
{
	return WdfIoTargetSendIoctlSynchronously(g_SpbTarget, NULL,
		IOCTL_SPB_LOCK_CONTROLLER, NULL, NULL, NULL, NULL);
}

static NTSTATUS SpbUnlock(void)
{
	return WdfIoTargetSendIoctlSynchronously(g_SpbTarget, NULL,
		IOCTL_SPB_UNLOCK_CONTROLLER, NULL, NULL, NULL, NULL);
}

static NTSTATUS SpbWrite(const void* buf, ULONG len)
{
	WDF_MEMORY_DESCRIPTOR md;
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&md, (PVOID)buf, len);
	return WdfIoTargetSendWriteSynchronously(g_SpbTarget, NULL, &md, NULL, NULL, NULL);
}

static NTSTATUS SpbRead(void* buf, ULONG len)
{
	WDF_MEMORY_DESCRIPTOR md;
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&md, buf, len);
	return WdfIoTargetSendReadSynchronously(g_SpbTarget, NULL, &md, NULL, NULL, NULL);
}

/* Busy-wait until at least EC_SPI_CS_COOLDOWN_US has elapsed since the previous
 * transaction's CS deassert. No-op before the first transaction. */
static void SpiCooldownWait(void)
{
	LARGE_INTEGER now;
	LONGLONG neededTicks, elapsedTicks, remainingUs;

	if (g_PerfFreq.QuadPart == 0 || g_LastXferEnd.QuadPart == 0)
		return;

	neededTicks = (g_PerfFreq.QuadPart * EC_SPI_CS_COOLDOWN_US) / 1000000;
	for (;;) {
		now = KeQueryPerformanceCounter(NULL);
		elapsedTicks = now.QuadPart - g_LastXferEnd.QuadPart;
		if (elapsedTicks >= neededTicks)
			break;
		remainingUs = ((neededTicks - elapsedTicks) * 1000000) / g_PerfFreq.QuadPart;
		KeStallExecutionProcessor((ULONG)(remainingUs > 0 ? remainingUs : 1));
	}
}

/* Record the moment CS was deasserted (end of a transaction). */
static void SpiCooldownStamp(void)
{
	g_LastXferEnd = KeQueryPerformanceCounter(NULL);
}

/* ---- v3 host-command packet over SPI ---- */

static int ec_command_spi(UINT16 command, UINT8 version,
	const void* outdata, int outsize,
	void* indata, int insize)
{
	UINT8 reqbuf[sizeof(struct ec_host_request) + 256];
	UINT8 rx[EC_SPI_RX_MAX];
	struct ec_host_request* rq = (struct ec_host_request*)reqbuf;
	struct ec_host_response* rs;
	ULONG reqlen;
	int csum, i, frame, attempt, scanned, total, need;
	int rv = -EC_RES_ERROR;        /* last (retryable) failure */
	NTSTATUS status;

	if (!g_SpbTarget)
		return -EC_RES_ERROR;
	if ((size_t)outsize + sizeof(*rq) > sizeof(reqbuf))
		return -EC_RES_REQUEST_TRUNCATED;

	/* Build request: header + data, checksum so the whole packet sums to 0. */
	rq->struct_version = EC_HOST_REQUEST_VERSION;
	rq->checksum = 0;
	rq->command = command;
	rq->command_version = version;
	rq->reserved = 0;
	rq->data_len = (UINT16)outsize;
	if (outsize)
		memcpy(reqbuf + sizeof(*rq), outdata, outsize);

	reqlen = (ULONG)(sizeof(*rq) + outsize);
	csum = 0;
	for (i = 0; i < (int)reqlen; i++)
		csum += reqbuf[i];
	rq->checksum = (UINT8)(-csum);

	/*
	 * Retry only genuine transport errors / corruption (see EC_SPI_CMD_RETRIES);
	 * the EC simply being slow to respond is NOT a retry case -- see below.
	 */
	for (attempt = 0; attempt < EC_SPI_CMD_RETRIES; attempt++) {
		/* Honor the inter-transaction CS cooldown before asserting CS again. */
		SpiCooldownWait();

		status = SpbLock();
		if (!NT_SUCCESS(status)) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "SPI lock failed %x\n", status);
			rv = -EC_RES_ERROR;
			continue;
		}

		/*
		 * One CS assertion held across the whole exchange: write the request,
		 * then KEEP CLOCKING (chunk reads, CS still asserted by the lock) and
		 * scan for the EC's 0xEC frame-start. The EC streams wait-state bytes
		 * (0xFD/0xFF) while it processes a command; the host must keep clocking
		 * under the SAME CS until the frame appears. Reading one fixed window and
		 * then deasserting + re-requesting (the old behavior) collides with the
		 * EC's in-progress response and makes it log "SPI rx bad data" /
		 * "Invalid version number". This mirrors Linux cros_ec_spi wait_for_frame.
		 */
		frame = -1; scanned = 0; total = 0; need = -1;
		status = SpbWrite(reqbuf, reqlen);
		while (NT_SUCCESS(status) && total + EC_SPI_RX_CHUNK <= (int)sizeof(rx)) {
			status = SpbRead(rx + total, EC_SPI_RX_CHUNK);
			if (!NT_SUCCESS(status))
				break;
			total += EC_SPI_RX_CHUNK;

			if (frame < 0) {
				for (; scanned < total; scanned++) {
					if (rx[scanned] == EC_SPI_FRAME_START) {
						frame = scanned + 1;
						break;
					}
				}
			}
			if (frame >= 0) {
				/* Once the header is in, learn the data length and stop when the
				 * full header+data has been clocked in. */
				if (need < 0 && total - frame >= (int)sizeof(struct ec_host_response)) {
					rs = (struct ec_host_response*)(rx + frame);
					if (rs->struct_version != EC_HOST_RESPONSE_VERSION ||
						rs->data_len > (UINT16)insize)
						break;            /* corrupt / too big -> handled below */
					need = (int)(sizeof(*rs) + rs->data_len);
				}
				if (need >= 0 && total - frame >= need)
					break;                /* full response captured */
			}
		}

		SpbUnlock();
		/* CS is now deasserted; start the cooldown clock for the next transaction. */
		SpiCooldownStamp();

		if (!NT_SUCCESS(status)) {       /* transport failure -> retry */
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "SPI xfer failed %x\n", status);
			rv = -EC_RES_ERROR;
			continue;
		}
		if (frame < 0 || total - frame < (int)sizeof(struct ec_host_response)) {
			rv = -EC_RES_INVALID_RESPONSE;     /* never framed within budget -> retry */
			continue;
		}
		rs = (struct ec_host_response*)(rx + frame);
		if (rs->struct_version != EC_HOST_RESPONSE_VERSION) {
			rv = -EC_RES_INVALID_RESPONSE;     /* corrupted frame -> retry */
			continue;
		}
		if (rs->data_len > (UINT16)insize)
			return -EC_RES_RESPONSE_TOO_BIG;   /* real mismatch -> do not retry */
		if (total - frame < (int)(sizeof(*rs) + rs->data_len)) {
			rv = -EC_RES_INVALID_RESPONSE;     /* incomplete data -> retry */
			continue;
		}

		/* Verify checksum over header + data. */
		csum = 0;
		for (i = 0; i < (int)(sizeof(*rs) + rs->data_len); i++)
			csum += ((UINT8*)rs)[i];
		if ((UINT8)csum) {
			CrosEcBusPrint(DEBUG_LEVEL_INFO, DBG_IOCTL, "SPI response bad checksum, retrying\n");
			rv = -EC_RES_INVALID_CHECKSUM;     /* wire corruption -> retry */
			continue;
		}

		/* Valid, framed, checksummed response: the EC's result is authoritative. */
		if (rs->result)
			return -EECRESULT - rs->result;

		if (indata && rs->data_len)
			memcpy(indata, rx + frame + sizeof(*rs), rs->data_len);
		return rs->data_len;
	}

	/* Retries exhausted. */
	return rv;
}

/* SPI ECs have no memory-mapped window; read it via the host command. */
static int ec_readmem_spi(int offset, int bytes, void* dest)
{
	struct ec_params_read_memmap p;
	UINT8* s = (UINT8*)dest;
	int rv, cnt;

	if (bytes) {                 /* fixed length */
		p.offset = (UINT8)offset;
		p.size = (UINT8)bytes;
		rv = ec_command_proto(EC_CMD_READ_MEMMAP, 0, &p, sizeof(p), dest, bytes);
		return rv;
	}

	/* string: read a byte at a time until NUL (or end of the text region) */
	for (cnt = 0; offset + cnt < EC_MEMMAP_SIZE; cnt++) {
		p.offset = (UINT8)(offset + cnt);
		p.size = 1;
		rv = ec_command_proto(EC_CMD_READ_MEMMAP, 0, &p, sizeof(p), s + cnt, 1);
		if (rv < 0)
			return rv;
		if (s[cnt] == '\0')
			break;
	}
	return cnt;
}

/* Open the SPB connection and install the SPI transport ops. Called from
 * OnPrepareHardware when an SPI serial-bus connection resource is present. */
NTSTATUS comm_init_spi(WDFDEVICE Device, LARGE_INTEGER ConnectionId)
{
	DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
	WDF_IO_TARGET_OPEN_PARAMS openParams;
	WDFIOTARGET target = NULL;
	NTSTATUS status;

	status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
		ConnectionId.LowPart, ConnectionId.HighPart);
	if (!NT_SUCCESS(status))
		return status;

	status = WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, &target);
	if (!NT_SUCCESS(status))
		return status;

	WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, &path,
		(GENERIC_READ | GENERIC_WRITE));
	status = WdfIoTargetOpen(target, &openParams);
	if (!NT_SUCCESS(status)) {
		CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_INIT,
			"Failed to open SPB target %x\n", status);
		WdfObjectDelete(target);
		return status;
	}

	g_SpbTarget = target;
	(void)KeQueryPerformanceCounter(&g_PerfFreq);  /* ticks/sec for the CS cooldown */
	g_LastXferEnd.QuadPart = 0;                     /* first transaction does not wait */
	ec_command_proto = ec_command_spi;
	ec_readmem = ec_readmem_spi;
	ec_max_outsize = EC_LPC_HOST_PACKET_SIZE - sizeof(struct ec_host_request);
	ec_max_insize = EC_LPC_HOST_PACKET_SIZE - sizeof(struct ec_host_response);

	CrosEcBusPrint(DEBUG_LEVEL_INFO, DBG_INIT, "CrosEC SPI transport ready\n");
	return STATUS_SUCCESS;
}

VOID comm_release_spi(void)
{
	if (g_SpbTarget) {
		WdfIoTargetClose(g_SpbTarget);
		g_SpbTarget = NULL;
	}
}
