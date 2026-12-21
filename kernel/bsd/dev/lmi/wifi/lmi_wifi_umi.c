/* K30 Pro (lmi / SM8250) QCA6390 PCIe0 + SMMU + MHI + QRTR Wi-Fi bring-up.
 * Ported from verified k30pro-ios-por hakios.umi_wifi.c + thyme_wifi_umi.c,
 * wired to iOS 26 redwood_qmi / redwood_lx / redwood_net / redwood_apple80211.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/redwood_lx.h>
#include <sys/redwood_qrtr.h>
#include <sys/redwood_qmi.h>
#include "umi_pcie.h"
#include "umi_mhi.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void annibale_tl(const char *, ...) __printflike(1, 2);
extern int lmi_rpmh_wifi_power(void);
extern int lmi_wifi_smmu_run(int (*action)(void *), void *context);
extern void lmi_wifi_smmu_quiesce(void);
extern bool lmi_wifi_radio_msi(unsigned long long *address, uint32_t *data, uint32_t *first_spi);
extern void *lmi_wifi_radio_memory(unsigned long size, unsigned long long *address);
extern void *lmi_wifi_radio_memory_at(unsigned long size, unsigned long long address);
extern const uint8_t *lmi_wifi_driver_file(const char *name, uint64_t *size);
extern int lmi_lx_start(void);
extern void lmi_lx_stop(void);
extern void lmi_lx_net_early(void);

bool lmi_wifi_init(void);
void lmi_wifi_radio_reset(void);
int lmi_wifi_radio_boot(void);
bool lmi_wifi_radio_running(void);
void lmi_wifi_stop(void);
void lmi_wifi_quiesce(void);

#define UMI_QRTR_SERVICE_MAX 16u
#define UMI_QRTR_LOOKUP_MAX 4u
#define UMI_QRTR_PORT_FIRST 0x400u
#define UMI_QRTR_HEADER_SIZE 32u
#define UMI_QRTR_PACKET_MAX 8192u
#define UMI_QRTR_NODE_APPS 1u

struct umi_qrtr_service {
	bool valid;
	uint32_t service, version, instance, node, port;
};

struct umi_qrtr_lookup {
	bool valid;
	uint32_t service, version, instance;
};

struct redwood_qrtr_port {
	uint32_t number;
	bool active;
	redwood_qrtr_receive_t receive;
	redwood_qrtr_server_t server;
	void *context;
	struct umi_qrtr_lookup lookups[UMI_QRTR_LOOKUP_MAX];
};

struct umi_qrtr_state {
	struct umi_mhi *mhi;
	uint32_t next_port;
	bool resume_pending;
	uint32_t resume_local_node, resume_local_port, resume_remote_node, resume_remote_port;
	struct redwood_qrtr_port port;
	struct umi_qrtr_service services[UMI_QRTR_SERVICE_MAX];
};

static struct umi_qrtr_state umi_qrtr;
static uint8_t umi_qrtr_tx_packet[UMI_QRTR_PACKET_MAX];
static LCK_GRP_DECLARE(lmi_wifi_lck_grp, "lmi-wifi");
static LCK_MTX_DECLARE(umi_mhi_lock, &lmi_wifi_lck_grp);
static bool umi_poll_wanted, umi_poll_finished;
static struct umi_pcie *umi_active_pcie;
static bool umi_service_wanted, umi_service_finished = true;

/* Fixed QCA6390 firmware IOVA windows (FW DDR, CAL, M3). */
static struct {
	unsigned type;
	unsigned long size;
	unsigned long long address;
	void *memory;
} umi_firmware_memory[] = {
	{ 1, 0x5e0000, 0xa1000000, NULL },
	{ 4, 0xd8000,  0xa1600000, NULL },
	{ 3, 0x411bc,  0xa1880000, NULL },
};

int
lx_os_radio_firmware_memory(unsigned type, unsigned long size, void **memory,
    unsigned long long *address)
{
	for (unsigned i = 0; i < sizeof(umi_firmware_memory) / sizeof(umi_firmware_memory[0]); i++) {
		if (umi_firmware_memory[i].type != type) {
			continue;
		}
		/* K30 Pro m3.bin is 266668 bytes vs 266684 reserved: accept <= size. */
		if (size > umi_firmware_memory[i].size || !umi_firmware_memory[i].memory) {
			return EINVAL;
		}
		*memory = umi_firmware_memory[i].memory;
		*address = umi_firmware_memory[i].address;
		return 0;
	}
	return ENODEV;
}

static uint32_t
umi_qrtr_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
	    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void
umi_qrtr_put_le32(uint8_t *p, uint32_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
	p[2] = (uint8_t)(value >> 16);
	p[3] = (uint8_t)(value >> 24);
}

static bool
umi_qrtr_matches(const struct umi_qrtr_lookup *lookup, const struct umi_qrtr_service *service)
{
	return lookup->valid && lookup->service == service->service &&
	    (!lookup->version || lookup->version == service->version) &&
	    (!lookup->instance || lookup->instance == service->instance);
}

static int
umi_qrtr_flush_resume(void)
{
	for (unsigned guard = 0; guard < 8 && umi_qrtr.resume_pending; guard++) {
		if (umi_qrtr.mhi == NULL) {
			return ENXIO;
		}
		uint8_t packet[UMI_QRTR_HEADER_SIZE + 20];
		memset(packet, 0, sizeof(packet));
		umi_qrtr_put_le32(packet, 1);
		umi_qrtr_put_le32(packet + 4, 7); /* RESUME_TX */
		umi_qrtr_put_le32(packet + 8, umi_qrtr.resume_local_node);
		umi_qrtr_put_le32(packet + 12, umi_qrtr.resume_local_port);
		umi_qrtr_put_le32(packet + 20, 20);
		umi_qrtr_put_le32(packet + 24, umi_qrtr.resume_remote_node);
		umi_qrtr_put_le32(packet + 28, umi_qrtr.resume_remote_port);
		umi_qrtr_put_le32(packet + 32, 7);
		umi_qrtr_put_le32(packet + 36, umi_qrtr.resume_local_node);
		umi_qrtr_put_le32(packet + 40, umi_qrtr.resume_local_port);
		umi_qrtr.resume_pending = false;
		int error = umi_mhi_send_qrtr_packet(umi_qrtr.mhi, packet, sizeof(packet),
		    5000, UINT16_MAX);
		if (error) {
			return error;
		}
	}
	return umi_qrtr.resume_pending ? ELOOP : 0;
}

static void
umi_qrtr_notify(const struct umi_qrtr_service *service, bool arrived)
{
	struct redwood_qrtr_port *port = &umi_qrtr.port;
	if (!port->active || port->server == NULL) {
		return;
	}
	for (unsigned i = 0; i < UMI_QRTR_LOOKUP_MAX; i++) {
		if (umi_qrtr_matches(&port->lookups[i], service)) {
			port->server(port->context, arrived, service->service, service->version,
			    service->instance, service->node, service->port);
		}
	}
}

static void
umi_qrtr_packet(void *context, const void *packet_data, size_t length)
{
	struct umi_qrtr_state *state = context;
	const uint8_t *packet = packet_data;
	if (state != &umi_qrtr || length < UMI_QRTR_HEADER_SIZE ||
	    umi_qrtr_get_le32(packet) != 1) {
		return;
	}
	uint32_t type = umi_qrtr_get_le32(packet + 4);
	uint32_t src_node = umi_qrtr_get_le32(packet + 8);
	uint32_t src_port = umi_qrtr_get_le32(packet + 12);
	uint32_t size = umi_qrtr_get_le32(packet + 20);
	uint32_t dst_port = umi_qrtr_get_le32(packet + 28);
	if (size > length - UMI_QRTR_HEADER_SIZE) {
		return;
	}
	const uint8_t *payload = packet + UMI_QRTR_HEADER_SIZE;
	if (type == 4 && size >= 20 && umi_qrtr_get_le32(payload) == 4) {
		uint32_t instance = umi_qrtr_get_le32(payload + 8);
		struct umi_qrtr_service service = {
			.valid = true,
			.service = umi_qrtr_get_le32(payload + 4),
			.version = instance & 0xff,
			.instance = instance >> 8,
			.node = umi_qrtr_get_le32(payload + 12),
			.port = umi_qrtr_get_le32(payload + 16),
		};
		unsigned slot = UMI_QRTR_SERVICE_MAX;
		for (unsigned i = 0; i < UMI_QRTR_SERVICE_MAX; i++) {
			if (umi_qrtr.services[i].valid &&
			    umi_qrtr.services[i].service == service.service &&
			    umi_qrtr.services[i].instance == service.instance &&
			    umi_qrtr.services[i].node == service.node &&
			    umi_qrtr.services[i].port == service.port) {
				slot = i;
				break;
			}
			if (slot == UMI_QRTR_SERVICE_MAX && !umi_qrtr.services[i].valid) {
				slot = i;
			}
		}
		if (slot < UMI_QRTR_SERVICE_MAX) {
			umi_qrtr.services[slot] = service;
			umi_qrtr_notify(&service, true);
		}
		return;
	}
	if (type == 5 && size >= 20 && umi_qrtr_get_le32(payload) == 5) {
		uint32_t service_id = umi_qrtr_get_le32(payload + 4);
		uint32_t instance = umi_qrtr_get_le32(payload + 8);
		uint32_t node = umi_qrtr_get_le32(payload + 12);
		uint32_t port_id = umi_qrtr_get_le32(payload + 16);
		for (unsigned i = 0; i < UMI_QRTR_SERVICE_MAX; i++) {
			struct umi_qrtr_service *service = &umi_qrtr.services[i];
			if (service->valid && service->service == service_id &&
			    service->instance == (instance >> 8) && service->node == node &&
			    service->port == port_id) {
				struct umi_qrtr_service gone = *service;
				service->valid = false;
				umi_qrtr_notify(&gone, false);
			}
		}
		return;
	}
	if (type == 3) {
		for (unsigned i = 0; i < UMI_QRTR_SERVICE_MAX; i++) {
			if (umi_qrtr.services[i].valid && umi_qrtr.services[i].node == src_node) {
				struct umi_qrtr_service gone = umi_qrtr.services[i];
				umi_qrtr.services[i].valid = false;
				umi_qrtr_notify(&gone, false);
			}
		}
		return;
	}
	if (type == 1 && dst_port == umi_qrtr.port.number &&
	    umi_qrtr.port.active && umi_qrtr.port.receive != NULL) {
		umi_qrtr.port.receive(umi_qrtr.port.context, src_node, src_port,
		    payload, size);
		if (umi_qrtr_get_le32(packet + 16)) {
			umi_qrtr.resume_local_node = umi_qrtr_get_le32(packet + 24);
			umi_qrtr.resume_local_port = dst_port;
			umi_qrtr.resume_remote_node = src_node;
			umi_qrtr.resume_remote_port = src_port;
			umi_qrtr.resume_pending = true;
		}
	}
}

static struct redwood_qrtr_port *
umi_qrtr_open(redwood_qrtr_receive_t receive, redwood_qrtr_server_t server, void *context)
{
	struct redwood_qrtr_port *port = &umi_qrtr.port;
	lck_mtx_lock(&umi_mhi_lock);
	if (port->active || receive == NULL) {
		lck_mtx_unlock(&umi_mhi_lock);
		return NULL;
	}
	memset(port, 0, sizeof(*port));
	port->active = true;
	port->number = umi_qrtr.next_port++;
	port->receive = receive;
	port->server = server;
	port->context = context;
	lck_mtx_unlock(&umi_mhi_lock);
	return port;
}

static int
umi_qrtr_send_locked(struct redwood_qrtr_port *port, uint32_t node, uint32_t dst_port,
    const void *data, size_t length)
{
	if (port != &umi_qrtr.port || !port->active || umi_qrtr.mhi == NULL ||
	    data == NULL || length > UMI_QRTR_PACKET_MAX - UMI_QRTR_HEADER_SIZE) {
		return EMSGSIZE;
	}
	int error = umi_qrtr_flush_resume();
	if (error) {
		return error;
	}
	size_t padded = (length + 3u) & ~(size_t)3u;
	size_t frame_length = UMI_QRTR_HEADER_SIZE + padded;
	memset(umi_qrtr_tx_packet, 0, frame_length);
	umi_qrtr_put_le32(umi_qrtr_tx_packet, 1);
	umi_qrtr_put_le32(umi_qrtr_tx_packet + 4, 1);
	umi_qrtr_put_le32(umi_qrtr_tx_packet + 8, UMI_QRTR_NODE_APPS);
	umi_qrtr_put_le32(umi_qrtr_tx_packet + 12, port->number);
	umi_qrtr_put_le32(umi_qrtr_tx_packet + 20, (uint32_t)length);
	umi_qrtr_put_le32(umi_qrtr_tx_packet + 24, node);
	umi_qrtr_put_le32(umi_qrtr_tx_packet + 28, dst_port);
	memcpy(umi_qrtr_tx_packet + UMI_QRTR_HEADER_SIZE, data, length);

	uint16_t transaction = UINT16_MAX;
	if (length >= 3 && ((const uint8_t *)data)[0] == 0) {
		transaction = (uint16_t)((const uint8_t *)data)[1] |
		    (uint16_t)((const uint8_t *)data)[2] << 8;
	}
	error = umi_mhi_send_qrtr_packet(umi_qrtr.mhi, umi_qrtr_tx_packet,
	    frame_length, 10000, transaction);
	return error ? error : umi_qrtr_flush_resume();
}

static int
umi_qrtr_send(struct redwood_qrtr_port *port, uint32_t node, uint32_t dst_port,
    const void *data, size_t length)
{
	lck_mtx_lock(&umi_mhi_lock);
	int error = umi_qrtr_send_locked(port, node, dst_port, data, length);
	lck_mtx_unlock(&umi_mhi_lock);
	return error;
}

static int
umi_qrtr_lookup(struct redwood_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	lck_mtx_lock(&umi_mhi_lock);
	if (port != &umi_qrtr.port || !port->active) {
		lck_mtx_unlock(&umi_mhi_lock);
		return EINVAL;
	}
	unsigned slot;
	for (slot = 0; slot < UMI_QRTR_LOOKUP_MAX; slot++) {
		if (!port->lookups[slot].valid) {
			break;
		}
	}
	if (slot == UMI_QRTR_LOOKUP_MAX) {
		lck_mtx_unlock(&umi_mhi_lock);
		return ENOSPC;
	}
	port->lookups[slot] = (struct umi_qrtr_lookup){
		.valid = true, .service = service, .version = version, .instance = instance,
	};
	for (unsigned i = 0; i < UMI_QRTR_SERVICE_MAX; i++) {
		if (port->server != NULL && umi_qrtr.services[i].valid &&
		    umi_qrtr_matches(&port->lookups[slot], &umi_qrtr.services[i])) {
			port->server(port->context, true, umi_qrtr.services[i].service,
			    umi_qrtr.services[i].version, umi_qrtr.services[i].instance,
			    umi_qrtr.services[i].node, umi_qrtr.services[i].port);
		}
	}
	lck_mtx_unlock(&umi_mhi_lock);
	return 0;
}

static int
umi_qrtr_poll(struct redwood_qrtr_port *port, uint32_t timeout_ms)
{
	lck_mtx_lock(&umi_mhi_lock);
	unsigned received = 0;
	int error = EINVAL;
	if (port == &umi_qrtr.port && port->active && umi_qrtr.mhi != NULL) {
		error = umi_mhi_poll_ipcr(umi_qrtr.mhi, timeout_ms, &received);
		if (!error) {
			error = umi_qrtr_flush_resume();
		}
	}
	lck_mtx_unlock(&umi_mhi_lock);
	return error;
}

static void
umi_wifi_poll_thread(__unused void *argument)
{
	while (os_atomic_load(&umi_poll_wanted, acquire)) {
		int error = umi_qrtr_poll(&umi_qrtr.port, 1);
		if (error && error != EINVAL && error != EBUSY) {
			annibale_tl("LMI Wi-Fi: background MHI polling failed: %d\n", error);
			break;
		}
		struct timespec pause = { .tv_sec = 0, .tv_nsec = NSEC_PER_MSEC };
		msleep(&umi_poll_wanted, NULL, PZERO, "lmi-ipcr", &pause);
	}
	os_atomic_store(&umi_poll_finished, true, release);
}

static void
umi_qrtr_close(struct redwood_qrtr_port *port)
{
	lck_mtx_lock(&umi_mhi_lock);
	if (port == &umi_qrtr.port) {
		memset(port, 0, sizeof(*port));
	}
	lck_mtx_unlock(&umi_mhi_lock);
}

static const struct redwood_qrtr_ops umi_qrtr_ops = {
	.open = umi_qrtr_open,
	.send = umi_qrtr_send,
	.lookup = umi_qrtr_lookup,
	.close = umi_qrtr_close,
};

/* --- PCIe0 / MHI MMIO helpers -------------------------------------------- */

static struct {
	uint32_t address, size;
	vm_offset_t mapping;
} umi_pcie_regions[] = {
	{ 0x00100000, 0xa0000, 0 },  /* GCC */
	{ 0x0f900000, 0x80000, 0 },  /* Kona NORTH GPIO tile */
	{ 0x01c00000, 0x3000, 0 },   /* PARF */
	{ 0x01c06000, 0x1000, 0 },   /* PHY */
	{ 0x60000000, 0x1000, 0 },   /* DBI + ELBI */
	{ 0x60001000, 0x1000, 0 },   /* unrolled iATU */
	{ 0x60100000, 0x1000, 0 },   /* endpoint config space */
	{ 0x60300000, 0x100000, 0 }, /* QCA6390 BAR0 */
};

static vm_offset_t
umi_pcie_register(uint32_t address)
{
	if (address & 3) {
		return 0;
	}
	for (unsigned i = 0; i < sizeof(umi_pcie_regions) / sizeof(umi_pcie_regions[0]); i++) {
		uint32_t offset = address - umi_pcie_regions[i].address;
		if (offset <= umi_pcie_regions[i].size - 4) {
			return umi_pcie_regions[i].mapping + offset;
		}
	}
	annibale_tl("LMI PCIe: unmapped register %#x\n", address);
	return 0;
}

static uint32_t
umi_pcie_read(void *context, uint32_t address)
{
	(void)context;
	vm_offset_t reg = umi_pcie_register(address);
	if (!reg) {
		return UINT32_MAX;
	}
	uint32_t value = *(volatile uint32_t *)reg;
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

static void
umi_pcie_write(void *context, uint32_t address, uint32_t value)
{
	(void)context;
	vm_offset_t reg = umi_pcie_register(address);
	if (!reg) {
		return;
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)reg = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static int
umi_pcie_power(void *context)
{
	(void)context;
	return lmi_rpmh_wifi_power();
}

static void
umi_pcie_delay(void *context, unsigned us)
{
	(void)context;
	delay(us);
}

static void
umi_pcie_report(void *context, const char *stage, uint32_t value)
{
	(void)context;
	annibale_tl("LMI PCIe: %s = %#x\n", stage, value);
}

static uint32_t
umi_mhi_read(void *context, uint32_t offset)
{
	(void)context;
	return offset <= 0xffc && !(offset & 3) ? umi_pcie_read(NULL, 0x60300000 + offset) : UINT32_MAX;
}

static void
umi_mhi_write(void *context, uint32_t offset, uint32_t value)
{
	(void)context;
	if (offset <= 0xffc && !(offset & 3)) {
		umi_pcie_write(NULL, 0x60300000 + offset, value);
	}
}

static int
umi_mhi_allocate(void *context, size_t size, struct umi_mhi_dma *dma)
{
	(void)context;
	unsigned long long address = 0;
	if (size > 16u * 1024u * 1024u) {
		return EINVAL;
	}
	dma->size = round_page(size);
	dma->bytes = lmi_wifi_radio_memory(dma->size, &address);
	dma->address = address;
	return dma->bytes ? 0 : ENOMEM;
}

static void
umi_mhi_sync(void *context, const struct umi_mhi_dma *dma)
{
	(void)context;
	(void)dma;
	__asm__ volatile("dsb osh" ::: "memory");
}

bool
lmi_wifi_radio_running(void)
{
	lck_mtx_lock(&umi_mhi_lock);
	bool running = umi_qrtr.mhi && umi_qrtr.mhi->ipcr_started && !umi_qrtr.mhi->poisoned;
	lck_mtx_unlock(&umi_mhi_lock);
	return running;
}

void
lmi_wifi_radio_reset(void)
{
	lck_mtx_lock(&umi_mhi_lock);
	if (umi_active_pcie && umi_qrtr.mhi) {
		umi_pcie_quiesce(umi_active_pcie);
		umi_qrtr.mhi->ipcr_started = false;
		for (unsigned i = 0; i < UMI_QRTR_SERVICE_MAX; i++) {
			if (!umi_qrtr.services[i].valid) {
				continue;
			}
			struct umi_qrtr_service service = umi_qrtr.services[i];
			umi_qrtr.services[i].valid = false;
			umi_qrtr_notify(&service, false);
		}
		umi_qrtr.resume_pending = false;
		annibale_tl("LMI Wi-Fi: endpoint reset for post-cal restart\n");
	}
	lck_mtx_unlock(&umi_mhi_lock);
}

int
lmi_wifi_radio_boot(void)
{
	lck_mtx_lock(&umi_mhi_lock);
	struct umi_mhi *mhi = umi_qrtr.mhi;
	struct umi_pcie *pcie = umi_active_pcie;
	int error = ENXIO;
	if (!mhi || !pcie) {
		goto out;
	}
	if (mhi->ipcr_started && !mhi->poisoned) {
		error = 0;
		goto out;
	}
	const struct umi_mhi_io *mhi_io = mhi->io;
	const struct umi_pcie_io *pcie_io = pcie->io;
	if (!mhi_io || !pcie_io) {
		goto out;
	}
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		delay(attempt ? 100000 : 50000);
		memset(pcie, 0, sizeof(*pcie));
		error = umi_pcie_enumerate(pcie, pcie_io);
		if (!error) {
			break;
		}
		annibale_tl("LMI Wi-Fi: re-enumerate attempt %u failed errno=%d\n", attempt + 1, error);
	}
	if (error) {
		goto out;
	}
	memset(mhi, 0, sizeof(*mhi));
	error = umi_mhi_probe(mhi, mhi_io);
	if (!error) error = umi_pcie_prepare_radio(pcie);
	unsigned long long msi_address = 0;
	uint32_t data = 0, spi = 0;
	if (!error && !lmi_wifi_radio_msi(&msi_address, &data, &spi)) error = ENOMEM;
	if (!error) error = umi_pcie_setup_mhi_msi(pcie, msi_address, data);
	if (!error) error = umi_pcie_enable_dma(pcie);
	uint64_t size = 0;
	const uint8_t *firmware = lmi_wifi_driver_file("amss.bin", &size);
	if (!error && (!firmware || size < 512u * 1024u)) error = ENOENT;
	if (!error) error = umi_mhi_download_sbl(mhi, firmware, size);
	if (!error) error = umi_mhi_prepare_ready(mhi);
	if (!error) error = umi_mhi_download_amss(mhi, firmware, size);
	if (!error) error = umi_mhi_wait_mission(mhi);
	if (!error) error = umi_mhi_start_ipcr(mhi);
	if (!error) error = umi_mhi_send_qrtr_hello(mhi);
	if (error) umi_pcie_quiesce(pcie);
	annibale_tl("LMI Wi-Fi: post-cal firmware restart returned %d\n", error);
out:
	lck_mtx_unlock(&umi_mhi_lock);
	return error;
}

static int
lmi_wifi_bringup_in_smmu(void *context)
{
	struct umi_pcie *pcie = context;
	umi_active_pcie = pcie;
	memset(&umi_qrtr, 0, sizeof(umi_qrtr));
	umi_qrtr.next_port = UMI_QRTR_PORT_FIRST;
	const struct umi_mhi_io io = {
		.context = &umi_qrtr,
		.bar_size = 4096,
		.read32 = umi_mhi_read,
		.write32 = umi_mhi_write,
		.allocate = umi_mhi_allocate,
		.sync_for_device = umi_mhi_sync,
		.delay_us = umi_pcie_delay,
		.report = umi_pcie_report,
		.qrtr_packet = umi_qrtr_packet,
	};
	struct umi_mhi mhi = {0};
	umi_qrtr.mhi = &mhi;
	uint64_t size = 0;
	const uint8_t *firmware = lmi_wifi_driver_file("amss.bin", &size);
	annibale_tl("LMI Wi-Fi: amss.bin=%p size=%llu\n", firmware, size);
	int error = (!firmware || size < 512u * 1024u) ? ENOENT : umi_mhi_probe(&mhi, &io);
	if (!error) error = umi_pcie_prepare_radio(pcie);
	if (!error) {
		unsigned long long msi_address = 0;
		uint32_t data = 0, spi = 0;
		if (!lmi_wifi_radio_msi(&msi_address, &data, &spi)) {
			error = ENOMEM;
		} else {
			error = umi_pcie_setup_mhi_msi(pcie, msi_address, data);
		}
	}
	if (!error) error = umi_pcie_enable_dma(pcie);
	if (!error) error = umi_mhi_download_sbl(&mhi, firmware, size);
	if (!error) error = umi_mhi_prepare_ready(&mhi);
	if (!error) error = umi_mhi_download_amss(&mhi, firmware, size);
	if (!error) error = umi_mhi_wait_mission(&mhi);
	if (!error) error = umi_mhi_start_ipcr(&mhi);
	unsigned received = 0;
	if (!error) error = umi_mhi_send_qrtr_hello(&mhi);
	if (!error) error = umi_mhi_poll_ipcr(&mhi, 3000, &received);
	annibale_tl("LMI Wi-Fi: MHI Mission+IPCR errno=%d qrtr_rx=%u\n", error, received);

	if (!error) {
		redwood_qmi_set_transport(&umi_qrtr_ops);
		for (unsigned i = 0; i < sizeof(umi_firmware_memory) / sizeof(umi_firmware_memory[0]); i++) {
			umi_firmware_memory[i].memory = lmi_wifi_radio_memory_at(
			    umi_firmware_memory[i].size, umi_firmware_memory[i].address);
			if (!umi_firmware_memory[i].memory) {
				error = ENOMEM;
				break;
			}
		}
		os_atomic_store(&umi_poll_finished, false, relaxed);
		os_atomic_store(&umi_poll_wanted, true, release);
		if (!error) error = lx_os_thread("lmi-ipcr", umi_wifi_poll_thread, NULL);
		if (!error) {
			annibale_tl("LMI Wi-Fi: starting ath11k...\n");
			error = lmi_lx_start();
			annibale_tl("LMI Wi-Fi: ath11k start returned %d\n", error);
			if (!error) {
				annibale_tl("LMI Wi-Fi: station ready for iOS 26 Wi-Fi\n");
				while (os_atomic_load(&umi_service_wanted, acquire) &&
				    !os_atomic_load(&umi_poll_finished, acquire)) {
					struct timespec pause = { .tv_sec = 0, .tv_nsec = 100 * NSEC_PER_MSEC };
					msleep(&umi_service_wanted, NULL, PZERO, "lmi-wifi", &pause);
				}
				lmi_lx_stop();
			}
			os_atomic_store(&umi_poll_wanted, false, release);
			while (!os_atomic_load(&umi_poll_finished, acquire)) {
				struct timespec pause = { .tv_sec = 0, .tv_nsec = NSEC_PER_MSEC };
				msleep(&umi_poll_finished, NULL, PZERO, "lmi-ipcr-end", &pause);
			}
		}
		redwood_qmi_set_transport(NULL);
	}
	umi_qrtr.mhi = NULL;
	umi_pcie_quiesce(pcie);
	umi_active_pcie = NULL;
	return error;
}

static void
lmi_wifi_service_thread(__unused void *argument)
{
	/* Small settle delay so early boot/display/UFS complete cleanly first. */
	struct timespec settle = { .tv_sec = 1, .tv_nsec = 0 };
	msleep(&umi_service_wanted, NULL, PZERO, "lmi-wifi-settle", &settle);

	for (unsigned i = 0; i < sizeof(umi_pcie_regions) / sizeof(umi_pcie_regions[0]); i++) {
		umi_pcie_regions[i].mapping = ml_io_map(umi_pcie_regions[i].address, umi_pcie_regions[i].size);
		if (!umi_pcie_regions[i].mapping) {
			annibale_tl("LMI Wi-Fi: failed to map PCIe region %#x\n", umi_pcie_regions[i].address);
			goto done;
		}
	}
	const struct umi_pcie_io io = {
		.read32 = umi_pcie_read,
		.write32 = umi_pcie_write,
		.power_on = umi_pcie_power,
		.delay_us = umi_pcie_delay,
		.report = umi_pcie_report,
	};
	struct umi_pcie host = {0};
	annibale_tl("LMI Wi-Fi: enumerating QCA6390 on PCIe0...\n");
	int error = umi_pcie_enumerate(&host, &io);
	annibale_tl("LMI Wi-Fi: PCIe0 enumerate errno=%d\n", error);
	if (!error) {
		error = lmi_wifi_smmu_run(lmi_wifi_bringup_in_smmu, &host);
		annibale_tl("LMI Wi-Fi: session ended errno=%d\n", error);
	}
	umi_pcie_quiesce(&host);
done:
	os_atomic_store(&umi_service_finished, true, release);
}

void
lmi_wifi_stop(void)
{
	os_atomic_store(&umi_service_wanted, false, release);
	wakeup(&umi_service_wanted);
	for (unsigned i = 0; i < 400 && !os_atomic_load(&umi_service_finished, acquire); i++) {
		struct timespec pause = { .tv_sec = 0, .tv_nsec = 100 * NSEC_PER_MSEC };
		msleep(&umi_service_finished, NULL, PZERO, "lmi-wifi-end", &pause);
	}
	if (!os_atomic_load(&umi_service_finished, acquire) && umi_active_pcie) {
		umi_pcie_quiesce(umi_active_pcie);
	}
}

void
lmi_wifi_quiesce(void)
{
	os_atomic_store(&umi_service_wanted, false, release);
	if (umi_active_pcie) {
		umi_pcie_quiesce(umi_active_pcie);
	}
	lmi_wifi_smmu_quiesce();
}

bool
lmi_wifi_init(void)
{
	uint32_t enabled = 0;
	PE_parse_boot_argn("lmi_wifi", &enabled, sizeof(enabled));
	if (enabled == 0) {
		annibale_tl("LMI Wi-Fi: disabled (set lmi_wifi=1 to enable)\n");
		return false;
	}
	os_atomic_store(&umi_service_finished, false, relaxed);
	os_atomic_store(&umi_service_wanted, true, release);
	lmi_lx_net_early();
	int error = lx_os_thread("lmi-wifi", lmi_wifi_service_thread, NULL);
	if (error) {
		os_atomic_store(&umi_service_finished, true, release);
		os_atomic_store(&umi_service_wanted, false, release);
		annibale_tl("LMI Wi-Fi: failed to start service thread: %d\n", error);
		return false;
	}
	annibale_tl("LMI Wi-Fi: QCA6390 background startup scheduled\n");
	return true;
}
