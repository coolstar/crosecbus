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
#define EC_SPI_RX_CHUNK      32     /* one FIFO per read while waiting for 0xEC (Linux) */
#define EC_SPI_FRAME_DEADLINE_US 200000 /* wait for 0xEC (Linux EC_MSG_DEADLINE_MS) */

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

/* Retries. A request the EC provably rejected (0xFB/0xFC, a header/checksum
 * error result, or a stale repeat of the previous reply) is always re-sent.
 * After a lost, short or corrupt response the EC may already have run the
 * command, so commands with side effects are not re-sent then (see
 * EcCmdSafeToRepeat); ec_xfer_uncertain lets the MKBP handler resync its state
 * (once the queue is empty) in case an event was lost anyway. */
#define EC_SPI_CMD_RETRIES 5
#define EC_SPI_RETRY_DELAY_US 2000  /* let the EC settle (edk2 CrosEcLib) */

/* ---- SPB target primitives (synchronous; callers are at PASSIVE_LEVEL) ---- */

/*
 * Every SPB request is bounded. Without a timeout, a request the controller
 * never completes (e.g. while it is powering up) blocks this thread forever
 * with EcLock held, and with it every EC client. A timed-out request is
 * cancelled by WDF and fails with STATUS_IO_TIMEOUT; the command then takes
 * the normal retry path. Generous next to a real transfer (well under 1 ms
 * of clocking, plus a controller D0 transition).
 */
#define EC_SPI_SPB_TIMEOUT_MS 1000

static void SpbSendOptions(WDF_REQUEST_SEND_OPTIONS* opts)
{
	WDF_REQUEST_SEND_OPTIONS_INIT(opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
	WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(opts, WDF_REL_TIMEOUT_IN_MS(EC_SPI_SPB_TIMEOUT_MS));
}

static NTSTATUS SpbLock(void)
{
	WDF_REQUEST_SEND_OPTIONS opts;
	SpbSendOptions(&opts);
	return WdfIoTargetSendIoctlSynchronously(g_SpbTarget, NULL,
		IOCTL_SPB_LOCK_CONTROLLER, NULL, NULL, &opts, NULL);
}

static NTSTATUS SpbUnlock(void)
{
	WDF_REQUEST_SEND_OPTIONS opts;
	SpbSendOptions(&opts);
	return WdfIoTargetSendIoctlSynchronously(g_SpbTarget, NULL,
		IOCTL_SPB_UNLOCK_CONTROLLER, NULL, NULL, &opts, NULL);
}

static NTSTATUS SpbWrite(const void* buf, ULONG len)
{
	WDF_MEMORY_DESCRIPTOR md;
	WDF_REQUEST_SEND_OPTIONS opts;
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&md, (PVOID)buf, len);
	SpbSendOptions(&opts);
	return WdfIoTargetSendWriteSynchronously(g_SpbTarget, NULL, &md, NULL, &opts, NULL);
}

static NTSTATUS SpbRead(void* buf, ULONG len)
{
	WDF_MEMORY_DESCRIPTOR md;
	WDF_REQUEST_SEND_OPTIONS opts;
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&md, buf, len);
	SpbSendOptions(&opts);
	return WdfIoTargetSendReadSynchronously(g_SpbTarget, NULL, &md, NULL, &opts, NULL);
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

/*
 * Stale-reply filter. On battery (only) the MT8192 EC sometimes answers with a
 * byte-identical copy of its previous reply, which passes the checksum (likely
 * the EC waking from low-power idle; a 200 us CS setup delay did not help).
 * A reply identical to the last one is re-requested unless the request was
 * identical too, or it carries no data and isn't a success that should have.
 * Identical GET_NEXT_EVENT replies are always suspect. The EC most likely never
 * saw the request, so re-sending is safe. After EC_SPI_STALE_RETRIES repeats
 * the reply is accepted as real. Callers must hold EcLock (shared state).
 */
#define EC_SPI_STALE_RETRIES 2

static UINT8 g_LastFrame[EC_LPC_HOST_PACKET_SIZE];
static int g_LastFrameLen;          /* 0 = none yet */
static UINT8 g_LastReq[sizeof(struct ec_host_request) + 256];
static ULONG g_LastReqLen;

static BOOLEAN IsStaleFrame(const UINT8* req, ULONG reqlen, UINT16 command,
	int insize, const UINT8* frame, int len)
{
	const struct ec_host_response* rs = (const struct ec_host_response*)frame;

	if (g_LastFrameLen != len ||
		RtlCompareMemory(g_LastFrame, frame, len) != (SIZE_T)len)
		return FALSE;
	/* A data-less reply only matters if it's a success where data was expected;
	 * identical error replies (e.g. two INVALID_COMMANDs) are normal. */
	if (rs->data_len == 0 && (rs->result != 0 || insize == 0))
		return FALSE;
	if (command == EC_CMD_GET_NEXT_EVENT)
		return TRUE;
	if (g_LastReqLen == reqlen &&
		RtlCompareMemory(g_LastReq, req, reqlen) == reqlen)
		return FALSE;               /* same request, same answer */
	return TRUE;
}

static void RememberFrame(const UINT8* req, ULONG reqlen, const UINT8* frame, int len)
{
	RtlCopyMemory(g_LastReq, req, reqlen);
	g_LastReqLen = reqlen;
	RtlCopyMemory(g_LastFrame, frame, len);
	g_LastFrameLen = len;
}

/* Commands with side effects that ec_commands.h here doesn't define (values from
 * chrome-ec include/ec_commands.h, main). */
#define EC_CMD_SPI_FLASH_WRITE        0x0012
#define EC_CMD_SPI_FLASH_ERASE        0x0013
#define EC_CMD_SPI_FLASH_PROTECT      0x0015
#define EC_CMD_SPI_CONSOLE_SNAPSHOT   0x0097
#define EC_CMD_SPI_CONSOLE_READ       0x0098
#define EC_CMD_SPI_BATTERY_CUT_OFF    0x0099
#define EC_CMD_SPI_I2C_PASSTHRU       0x009E
#define EC_CMD_SPI_VBOOT_HASH         0x002A
#define EC_CMD_SPI_ENTERING_MODE      0x00B6
#define EC_CMD_SPI_CEC_WRITE_MSG      0x00B8
#define EC_CMD_SPI_CEC_READ_MSG       0x00B9
#define EC_CMD_SPI_REBOOT             0x00D1
#define EC_CMD_SPI_REBOOT_EC          0x00D2
#define EC_CMD_SPI_USB_PD_CONTROL     0x0101
#define EC_CMD_SPI_USB_PD_FW_UPDATE   0x0110
#define EC_CMD_SPI_RWSIG_ACTION       0x011D
#define EC_CMD_SPI_REBOOT_AP_ON_G3    0x0127
#define EC_CMD_SPI_TYPEC_CONTROL      0x0132

/*
 * Whether a command may be sent again when the EC may already have run it.
 * Most commands are reads or writes of an absolute value, and child drivers
 * (battery, charger, PD, thermal...) rely on a glitched read being retried, so
 * the default is yes. The exceptions are commands that act (reboot, flash,
 * battery cut-off, PD role/mux control), that dequeue or clear state the host
 * would then lose (console read, host-event clear, ACPI query, motion FIFO), and
 * passthrough to another chip, whose command set we can't judge. GET_NEXT_EVENT
 * dequeues too, but a lost event is covered by the ec_xfer_uncertain resync, so
 * it stays retryable.
 */
static BOOLEAN EcCmdSafeToRepeat(UINT16 command)
{
	if (command >= EC_CMD_PASSTHRU_OFFSET(1))
		return FALSE;   /* forwarded to a PD chip or similar */

	switch (command) {
	case EC_CMD_SPI_FLASH_WRITE:
	case EC_CMD_SPI_FLASH_ERASE:
	case EC_CMD_SPI_FLASH_PROTECT:
	case EC_CMD_SPI_CONSOLE_SNAPSHOT:
	case EC_CMD_SPI_CONSOLE_READ:
	case EC_CMD_SPI_BATTERY_CUT_OFF:
	case EC_CMD_SPI_I2C_PASSTHRU:
	case EC_CMD_SPI_VBOOT_HASH:
	case EC_CMD_SPI_ENTERING_MODE:
	case EC_CMD_SPI_CEC_WRITE_MSG:
	case EC_CMD_SPI_CEC_READ_MSG:
	case EC_CMD_SPI_REBOOT:
	case EC_CMD_SPI_REBOOT_EC:
	case EC_CMD_SPI_USB_PD_CONTROL:
	case EC_CMD_SPI_USB_PD_FW_UPDATE:
	case EC_CMD_SPI_RWSIG_ACTION:
	case EC_CMD_SPI_REBOOT_AP_ON_G3:
	case EC_CMD_SPI_TYPEC_CONTROL:
	case EC_CMD_ACPI_QUERY_EVENT:
	case EC_CMD_HOST_EVENT_CLEAR:
	case EC_CMD_HOST_EVENT_CLEAR_B:
	case EC_CMD_HOST_EVENT:
	case EC_CMD_MOTION_SENSE_CMD:
	case EC_CMD_MKBP_SIMULATE_KEY:
	case EC_CMD_KEYBOARD_FACTORY_TEST:
		return FALSE;
	default:
		return TRUE;
	}
}

/* Results meaning the request arrived corrupted, so the EC never ran it. */
static BOOLEAN EcRejectedRequest(UINT16 result)
{
	switch (result) {
	case EC_RES_INVALID_CHECKSUM:
	case EC_RES_INVALID_HEADER:
	case EC_RES_REQUEST_TRUNCATED:
	case EC_RES_INVALID_HEADER_VERSION:
	case EC_RES_INVALID_HEADER_CRC:
	case EC_RES_INVALID_DATA_CRC:
		return TRUE;
	default:
		return FALSE;
	}
}

static int ec_command_spi(UINT16 command, UINT8 version,
	const void* outdata, int outsize,
	void* indata, int insize)
{
	UINT8 reqbuf[sizeof(struct ec_host_request) + 256];
	UINT8 chunk[EC_SPI_RX_CHUNK];
	UINT8 resp[EC_LPC_HOST_PACKET_SIZE];   /* header + data, from just after 0xEC */
	struct ec_host_request* rq = (struct ec_host_request*)reqbuf;
	struct ec_host_response* rs = (struct ec_host_response*)resp;
	ULONG reqlen;
	int csum, i, attempt, got, need, staleSeen = 0;
	BOOLEAN frame, rejected, badHeader;
	LARGE_INTEGER deadline;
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

	for (attempt = 0; attempt < EC_SPI_CMD_RETRIES; attempt++) {
		if (attempt > 0) {
			/* Callers are at PASSIVE_LEVEL. */
			LARGE_INTEGER delay;
			delay.QuadPart = -10LL * EC_SPI_RETRY_DELAY_US;
			KeDelayExecutionThread(KernelMode, FALSE, &delay);
		}

		/* Honor the inter-transaction CS cooldown before asserting CS again. */
		SpiCooldownWait();

		status = SpbLock();
		if (!NT_SUCCESS(status)) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "SPI lock failed %x\n", status);
			rv = -EC_RES_ERROR;
			continue;
		}

		/*
		 * One CS assertion for the whole exchange (as Linux): write the request,
		 * read chunks until 0xEC, then read exactly the header and data_len.
		 */
		frame = FALSE; rejected = FALSE; badHeader = FALSE; got = 0; need = -1;
		deadline.QuadPart = KeQueryPerformanceCounter(NULL).QuadPart +
			(g_PerfFreq.QuadPart * EC_SPI_FRAME_DEADLINE_US) / 1000000;
		status = SpbWrite(reqbuf, reqlen);

		while (NT_SUCCESS(status) && !frame) {
			status = SpbRead(chunk, sizeof(chunk));
			if (!NT_SUCCESS(status))
				break;
			for (i = 0; i < (int)sizeof(chunk); i++) {
				if (chunk[i] == EC_SPI_FRAME_START) {
					frame = TRUE;
					got = (int)sizeof(chunk) - (i + 1);
					memcpy(resp, chunk + i + 1, got);
					break;
				}
				if (chunk[i] == EC_SPI_RX_BAD_DATA || chunk[i] == EC_SPI_NOT_READY) {
					rejected = TRUE;   /* EC dropped the request unexecuted */
					break;
				}
			}
			if (rejected)
				break;
			if (!frame && KeQueryPerformanceCounter(NULL).QuadPart > deadline.QuadPart)
				break;                 /* EC never started the response */
		}

		if (NT_SUCCESS(status) && frame && got < (int)sizeof(*rs)) {
			status = SpbRead(resp + got, (ULONG)(sizeof(*rs) - got));
			if (NT_SUCCESS(status))
				got = (int)sizeof(*rs);
		}
		if (NT_SUCCESS(status) && frame) {
			/* Impossible header: wire corruption. */
			if (rs->struct_version != EC_HOST_RESPONSE_VERSION ||
				rs->reserved != 0 ||
				rs->data_len > sizeof(resp) - sizeof(*rs)) {
				badHeader = TRUE;
			}
			else {
				need = (int)(sizeof(*rs) + rs->data_len);
				if (got < need) {
					status = SpbRead(resp + got, (ULONG)(need - got));
					if (NT_SUCCESS(status))
						got = need;
				}
			}
		}

		SpbUnlock();
		/* CS is now deasserted; start the cooldown clock for the next transaction. */
		SpiCooldownStamp();

		if (rejected) {                  /* EC never ran it -> safe retry */
			rv = -EC_RES_INVALID_RESPONSE;
			continue;
		}

		/* Below here the EC may have run the command. */
		if (!NT_SUCCESS(status)) {
			CrosEcBusPrint(DEBUG_LEVEL_ERROR, DBG_IOCTL, "SPI xfer failed %x\n", status);
			rv = -EC_RES_ERROR;
		}
		else if (!frame || badHeader || need < 0 || got < need) {
			rv = -EC_RES_INVALID_RESPONSE;  /* no frame / corrupt header / short */
		}
		else {
			/* Verify checksum over header + data. */
			csum = 0;
			for (i = 0; i < need; i++)
				csum += resp[i];
			if ((UINT8)csum) {
				CrosEcBusPrint(DEBUG_LEVEL_INFO, DBG_IOCTL, "SPI response bad checksum\n");
				rv = -EC_RES_INVALID_CHECKSUM;
			}
			else {
				/* Valid frame, but possibly a stale repeat (see IsStaleFrame). */
				if (staleSeen < EC_SPI_STALE_RETRIES &&
					IsStaleFrame(reqbuf, reqlen, command, insize, resp, need)) {
					staleSeen++;
					InterlockedIncrement(&ec_xfer_uncertain);
					rv = -EC_RES_INVALID_RESPONSE;
					continue;
				}
				RememberFrame(reqbuf, reqlen, resp, need);
				if (EcRejectedRequest(rs->result)) {
					rv = -EECRESULT - rs->result;
					continue;
				}
				if (rs->result)
					return -EECRESULT - rs->result;
				if (rs->data_len > (UINT16)insize)
					return -EC_RES_RESPONSE_TOO_BIG;   /* verified, so a real mismatch */

				if (indata && rs->data_len)
					memcpy(indata, resp + sizeof(*rs), rs->data_len);
				return rs->data_len;
			}
		}

		InterlockedIncrement(&ec_xfer_uncertain);

		/* The EC may have acted on it: don't run side effects twice. */
		if (!EcCmdSafeToRepeat(command))
			return rv;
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

	g_LastFrameLen = 0;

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
