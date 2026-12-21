#include <libkern/libkern.h>
#include <stdint.h>

extern const uint8_t lmi_qca6390_amss_start[], lmi_qca6390_amss_end[];
extern const uint8_t lmi_qca6390_m3_start[], lmi_qca6390_m3_end[];
extern const uint8_t lmi_qca6390_board_start[], lmi_qca6390_board_end[];
extern const uint8_t lmi_qca6390_regdb_start[], lmi_qca6390_regdb_end[];

const uint8_t *lmi_wifi_driver_file(const char *name, uint64_t *size);

const uint8_t *
lmi_wifi_driver_file(const char *name, uint64_t *size)
{
	const char *last;
	if (!name) {
		return NULL;
	}
	last = strrchr(name, '/');
	last = last ? last + 1 : name;

	if (strcmp(last, "amss.bin") == 0 || strcmp(last, "amss20.bin") == 0) {
		if (size) *size = (uint64_t)(lmi_qca6390_amss_end - lmi_qca6390_amss_start);
		return lmi_qca6390_amss_start;
	}
	if (strcmp(last, "m3.bin") == 0) {
		if (size) *size = (uint64_t)(lmi_qca6390_m3_end - lmi_qca6390_m3_start);
		return lmi_qca6390_m3_start;
	}
	if (strcmp(last, "board.bin") == 0 || strcmp(last, "bd_j1gl.elf") == 0 ||
	    strcmp(last, "bdwlan.elf") == 0) {
		if (size) *size = (uint64_t)(lmi_qca6390_board_end - lmi_qca6390_board_start);
		return lmi_qca6390_board_start;
	}
	if (strcmp(last, "regdb.bin") == 0 || strcmp(last, "regdb_xiaomi.bin") == 0) {
		if (size) *size = (uint64_t)(lmi_qca6390_regdb_end - lmi_qca6390_regdb_start);
		return lmi_qca6390_regdb_start;
	}
	return NULL;
}
