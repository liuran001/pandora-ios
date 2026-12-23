/*
 * The video decoder's firmware as one file (vpu40_2v.mbn: a signed ELF, 32 or 64 bit, with its hashes inside), read as
 * Linux's drivers/soc/qcom/mdt_loader.c does: what TrustZone is given to check (the ELF header with the table of segments,
 * then the segment of hashes), and which piece of the file goes where in the memory reserved for it. No count, offset or
 * size in the file is trusted. Plain C: workbench/iris_core_test.c runs it on the host.
 */
#ifndef HAKIOS_IRIS_FIRMWARE_H
#define HAKIOS_IRIS_FIRMWARE_H

#include <stdbool.h>
#include <stdint.h>

#define IRIS_FW_SEGMENTS        24
#define IRIS_FW_METADATA_MOST   0x20000u

struct iris_firmware {
	uint32_t header_bytes;                  /* the ELF header and the table, from the file's beginning */
	uint32_t hash_offset, hash_bytes;
	uint32_t count;
	struct {
		uint32_t file, file_bytes;      /* in the file */
		uint32_t at, bytes;             /* in the reserved memory, from its beginning; what the file does not have is zero */
	} segment[IRIS_FW_SEGMENTS];
	uint32_t span;                          /* bytes of the reserved memory in use, rounded up to 4 KB */
	bool relocatable;
};

static inline uint64_t
iris_fw_number(const uint8_t *at, unsigned bytes)
{
	uint64_t value = 0;

	while (bytes-- > 0) {
		value = value << 8 | at[bytes];
	}
	return value;
}

/* NULL and *fw filled in, or what is wrong with the file. `memory': where the reserved memory is, `room' how large. */
static inline const char *
iris_firmware_parse(const uint8_t *file, uint64_t size, uint64_t memory, uint32_t room, struct iris_firmware *fw)
{
	uint64_t table, lowest = ~0ull, highest = 0, base;
	uint32_t count, entry;
	bool wide;

	__builtin_memset(fw, 0, sizeof(*fw));
	if (file == 0 || size < 64 || size > (64u << 20) || file[0] != 0x7f || file[1] != 'E' || file[2] != 'L' || file[3] != 'F' ||
	    (file[4] != 1 && file[4] != 2) || file[5] != 1) {
		return "not a little-endian ELF file";
	}
	wide = file[4] == 2;
	table = wide ? iris_fw_number(file + 32, 8) : iris_fw_number(file + 28, 4);
	entry = (uint32_t)iris_fw_number(file + (wide ? 54 : 42), 2);
	count = (uint32_t)iris_fw_number(file + (wide ? 56 : 44), 2);
	if (entry != (wide ? 56u : 32u) || count < 3 || count > 64 || table > size || (uint64_t)count * entry > size - table) {
		return "its table of segments";
	}
	for (unsigned pass = 0; pass < 2; pass++) {
		base = fw->relocatable ? lowest & ~0xfffull : memory;
		for (uint32_t i = 0; i < count; i++) {
			const uint8_t *e = file + table + (uint64_t)i * entry;
			uint32_t type = (uint32_t)iris_fw_number(e, 4);
			uint32_t flags = (uint32_t)iris_fw_number(e + (wide ? 4 : 24), 4);
			uint64_t offset = wide ? iris_fw_number(e + 8, 8) : iris_fw_number(e + 4, 4);
			uint64_t place = wide ? iris_fw_number(e + 24, 8) : iris_fw_number(e + 12, 4);
			uint64_t file_bytes = wide ? iris_fw_number(e + 32, 8) : iris_fw_number(e + 16, 4);
			uint64_t bytes = wide ? iris_fw_number(e + 40, 8) : iris_fw_number(e + 20, 4);

			if (offset > size || file_bytes > size - offset) {
				return "a segment past the file's end";
			}
			if (i == 0 && pass == 0) {
				/* (the first entry is the headers themselves: not a loaded segment, in every signed image) */
				if (type == 1 || offset != 0 || file_bytes < table + (uint64_t)count * entry || file_bytes > IRIS_FW_METADATA_MOST) {
					return "its first segment is not the headers";
				}
				fw->header_bytes = (uint32_t)file_bytes;
			}
			if ((flags >> 24 & 7) == 2) {
				if (pass == 0) {
					if (fw->hash_bytes != 0 || file_bytes == 0 || file_bytes > IRIS_FW_METADATA_MOST) {
						return "its segment of hashes";
					}
					fw->hash_offset = (uint32_t)offset;
					fw->hash_bytes = (uint32_t)file_bytes;
				}
				continue;
			}
			if (type != 1 || bytes == 0) {
				continue;
			}
			if (file_bytes > bytes || bytes > room || place > ~0ull - bytes) {
				return "a segment's size";
			}
			if (pass == 0) {
				fw->relocatable = fw->relocatable || (flags >> 27 & 1) != 0;    /* QCOM_MDT_RELOCATABLE */
				lowest = place < lowest ? place : lowest;
				highest = place + bytes > highest ? place + bytes : highest;
				continue;
			}
			if (place < base || place - base > room || bytes > room - (place - base)) {
				return "a segment outside the memory reserved for it";
			}
			if (fw->count == IRIS_FW_SEGMENTS) {
				return "too many segments";
			}
			fw->segment[fw->count].file = (uint32_t)offset;
			fw->segment[fw->count].file_bytes = (uint32_t)file_bytes;
			fw->segment[fw->count].at = (uint32_t)(place - base);
			fw->segment[fw->count].bytes = (uint32_t)bytes;
			fw->count++;
		}
	}
	if (fw->hash_bytes == 0 || fw->count == 0) {
		return "no hashes, or nothing to load";
	}
	base = fw->relocatable ? lowest & ~0xfffull : memory;
	fw->span = (uint32_t)((highest - base + 0xfff) & ~0xfffull);
	return fw->span <= room ? 0 : "larger than the memory reserved for it";
}

#endif /* HAKIOS_IRIS_FIRMWARE_H */
