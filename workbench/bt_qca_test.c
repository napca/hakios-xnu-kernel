/*
 * The firmware a Qualcomm Bluetooth controller is given (drivers/board/bt_qca.h), as it is: what a file is, the
 * segments that carry it, which of them the controller answers, and what its answers say.
 *
 *   bt_qca_test SCENARIO
 */
#include "fakekernel.h"
#include "board/bt_qca.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* a TLV file of TYPE whose LENGTH bytes after the header word are what MAKE writes */
static uint32_t
tlv(uint8_t *file, uint8_t type, uint32_t length)
{
	file[0] = type;
	file[1] = (uint8_t)length;
	file[2] = (uint8_t)(length >> 8);
	file[3] = (uint8_t)(length >> 16);
	for (uint32_t i = 0; i < length; i++) {
		file[4 + i] = (uint8_t)(i * 13 + 5);
	}
	return 4 + length;
}

static uint8_t file[4096], command[300];

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* a patch, a configuration, an ELF file, and what is none of them */
static void
kinds(void)
{
	struct bt_qca_file f;
	uint32_t n;

	n = tlv(file, 1, 600);
	file[4 + 10] = BT_QCA_NO_EITHER;                /* the download mode */
	file[4 + 12] = 0x13;                            /* the product, the ROM build, the patch version */
	file[4 + 13] = 0x00;
	file[4 + 14] = 0x11;
	file[4 + 15] = 0x02;
	file[4 + 16] = 0x34;
	file[4 + 17] = 0x12;
	f = bt_qca_identify(file, n);
	CHECK(f.kind == BT_QCA_PATCH && f.mode == BT_QCA_NO_EITHER && f.product == 0x13 && f.rom_build == 0x211 && f.patch_version == 0x1234,
	    "a patch, its mode and its versions: %d %d %#x %#x %#x", f.kind, f.mode, f.product, f.rom_build, f.patch_version);
	file[4 + 10] = 9;
	CHECK(bt_qca_identify(file, n).mode == BT_QCA_ANSWERS_ALL, "a mode there is not: every answer waited for");
	CHECK(bt_qca_identify(file, n + 100).kind == BT_QCA_PATCH, "more bytes than the header says: still the patch");
	CHECK(bt_qca_identify(file, n - 1).kind == BT_QCA_NOT_ONE, "fewer than the header says: not one");
	n = tlv(file, 1, 21);
	CHECK(bt_qca_identify(file, n).kind == BT_QCA_NOT_ONE, "a patch without room for its own header");

	n = tlv(file, 2, 300);
	f = bt_qca_identify(file, n);
	CHECK(f.kind == BT_QCA_NVM && f.mode == BT_QCA_ANSWERS_ALL && f.product == 0, "a configuration");
	n = tlv(file, 2, 1);
	CHECK(bt_qca_identify(file, n).kind == BT_QCA_NVM, "a configuration of one byte");
	n = tlv(file, 2, 0);
	CHECK(bt_qca_identify(file, n).kind == BT_QCA_NOT_ONE, "one of nothing");
	n = tlv(file, 5, 30);
	CHECK(bt_qca_identify(file, n).kind == BT_QCA_NOT_ONE, "a type there is not");

	memset(file, 0, 64);
	memcpy(file, "\x7f" "ELF\x01\x01\x01", 7);
	CHECK(bt_qca_identify(file, 64).kind == BT_QCA_ELF && bt_qca_identify(file, 64).mode == BT_QCA_ANSWERS_ALL, "an ELF patch");
	CHECK(bt_qca_identify(file, 15).kind == BT_QCA_NOT_ONE, "too short to be one");
	CHECK(bt_qca_identify(file, 3).kind == BT_QCA_NOT_ONE && bt_qca_identify(NULL, 64).kind == BT_QCA_NOT_ONE, "nothing at all");
}

/* every byte of a file, in order, in segments of 243 at most, each the TLV request of 0xfc00 */
static void
segments(void)
{
	static const uint32_t sizes[] = { 1, 242, 243, 244, 486, 487, 1000 };

	for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
		uint32_t size = sizes[s], got = 0, count = bt_qca_segments(size);

		tlv(file, 2, size > 4 ? size - 4 : 1);
		CHECK(count == (size + 242) / 243, "%u bytes: %u segments", size, count);
		for (uint32_t i = 0; i < count; i++) {
			unsigned n = bt_qca_segment(command, sizeof(command), file, size, i);
			unsigned length = command[5];

			CHECK(n == 6 + length && command[0] == 1 && command[1] == 0x00 && command[2] == 0xfc && command[3] == 2 + length &&
			    command[4] == 0x1e, "%u bytes, segment %u: a TLV request of %u bytes", size, i, length);
			CHECK(length == (i + 1 < count ? 243 : size - 243 * i), "%u bytes, segment %u: %u bytes", size, i, length);
			CHECK(memcmp(command + 6, file + got, length) == 0, "%u bytes, segment %u: the file's bytes", size, i);
			got += length;
		}
		CHECK(got == size, "%u bytes: all of them sent", size);
		CHECK(bt_qca_segment(command, sizeof(command), file, size, count) == 0, "%u bytes: no segment after the last", size);
	}
	CHECK(bt_qca_segment(command, 6 + 242, file, 1000, 0) == 0, "no room for the segment: none");
	CHECK(bt_qca_segment(command, 6 + 243, file, 1000, 0) == 249, "room for it to the byte: made");
	CHECK(bt_qca_segments(0) == 0 && bt_qca_segment(command, sizeof(command), file, 0, 0) == 0, "an empty file: no segment");
}

/* which segments are answered, by the patch's download mode: the last one always */
static void
answered(void)
{
	for (uint32_t i = 0; i < 5; i++) {
		bool last = i == 4;

		CHECK(bt_qca_answered(BT_QCA_ANSWERS_ALL, 1000, i), "all: segment %u", i);
		CHECK(bt_qca_answered(BT_QCA_NO_COMPLETE, 1000, i), "only the vendor event: segment %u", i);
		CHECK(bt_qca_answered(BT_QCA_NO_VENDOR_EVENT, 1000, i) == last, "no vendor event: segment %u", i);
		CHECK(bt_qca_answered(BT_QCA_NO_EITHER, 1000, i) == last, "neither: segment %u", i);
	}
	CHECK(bt_qca_answered(BT_QCA_NO_EITHER, 243, 0), "one segment: answered");
}

/* The public 32-bit size contract includes the top of the range. No buffers
 * that large are needed to check counts or reject out-of-range indices. */
static void
segment_bounds(void)
{
	for (uint32_t delta = 0; delta < 512; delta++) {
		uint32_t size = UINT32_MAX - delta;
		CHECK(bt_qca_segments(size) == ((uint64_t)size + 242) / 243, "count does not wrap for %u", size);
	}
	for (unsigned mode = 0; mode <= 3; mode++) {
		CHECK(!bt_qca_answered(mode, 0, 0), "empty file has no answered segment");
		CHECK(!bt_qca_answered(mode, 243, 1) && !bt_qca_answered(mode, 243, UINT32_MAX), "invalid indices are not answered");
		CHECK(bt_qca_answered(mode, UINT32_MAX, bt_qca_segments(UINT32_MAX) - 1), "last segment still answered");
	}
	memset(command, 0xa5, sizeof(command));
	CHECK(bt_qca_segment(command, sizeof(command), file, 1000, UINT32_MAX) == 0, "huge index rejected before offset arithmetic");
	CHECK(command[0] == 0xa5, "rejected segment leaves command alone");
}

static void
segment_null(void)
{
	CHECK(bt_qca_segment(NULL, sizeof(command), file, 1, 0) == 0, "null output rejected");
	memset(command, 0xa5, sizeof(command));
	CHECK(bt_qca_segment(command, sizeof(command), NULL, 1, 0) == 0, "null firmware rejected");
	CHECK(command[0] == 0xa5, "no partial command for null firmware");
}

/* what an answer says: taken, refused, or no answer to a segment */
static void
answers(void)
{
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x04, 0x00 }, 6) == 1, "the vendor download response 0x04, status 0");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x04, 0x05 }, 6) == -1, "the vendor download response, an error");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x1e, 0x00 }, 6) == 0, "the outgoing request type is not a vendor response");
	CHECK(bt_qca_segment_answer(NULL, 6) == 0, "no event");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 4, 0x00, 0x04, 0x00 }, 6) == 0, "truncated vendor event");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x04, 0x00, 0xaa }, 7) == 0, "extra bytes not a whole H4 event");
	for (unsigned status = 0; status < 256; status++) {
		uint8_t event[] = { 4, 0xff, 3, 0, 4, (uint8_t)status };
		CHECK(bt_qca_segment_answer(event, sizeof(event)) == (status ? -1 : 1), "vendor status %u", status);
	}
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 4, 1, 0x00, 0xfc, 0x00 }, 7) == 1, "a Command Complete, status 0");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 4, 1, 0x00, 0xfc, 0x0c }, 7) == -1, "a Command Complete, an error");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x19, 0x00 }, 6) == 0, "a vendor event of another request");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x01, 0x1e, 0x00 }, 6) == 0, "a vendor event that is no response");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 2, 0x00, 0x1e }, 5) == 0, "one without a status");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0xff, 2, 0x00, 0x1e, 0x00 }, 6) == 0, "one whose length leaves its status out");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 4, 1, 0x03, 0x0c, 0x00 }, 7) == 0, "HCI_Reset's Command Complete");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 4, 1, 0x00, 0xfc }, 6) == 0, "one cut short");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 2, 0xff, 3, 0x00, 0x1e, 0x00 }, 6) == 0, "data, not an event");
	/* a Command Complete of 0xfc00 that says which request it answers (status, then the request): the TLV request's is a
	 * segment's; another's (the version's, 0x19) is not, whatever its status */
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 5, 1, 0x00, 0xfc, 0x00, 0x1e }, 8) == 1, "of the TLV request, status 0");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 5, 1, 0x00, 0xfc, 0x02, 0x1e }, 8) == -1, "of the TLV request, an error");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 5, 1, 0x00, 0xfc, 0x00, 0x19 }, 8) == 0, "of the version's request");
	CHECK(bt_qca_segment_answer((const uint8_t[]){ 4, 0x0e, 5, 1, 0x00, 0xfc, 0x00 }, 7) == 0, "truncated Command Complete refused");
}

static void
nvm_polled(void)
{
	uint8_t original[64], expected[64];
	/* Two tag headers (12 bytes), transport (3) and sleep (1), then an unknown tag (2). */
	uint32_t n = tlv(file, 2, 42);
	memset(file + 4, 0, 42);
	file[4] = 17; file[6] = 3;
	file[16] = 0xff; file[17] = 0x55; file[18] = 0x0e;
	file[19] = 27; file[21] = 1; file[31] = 0xff;
	file[32] = 99; file[34] = 2; file[44] = 0xab; file[45] = 0xcd;
	memcpy(original, file, n);
	memcpy(expected, file, n);
	expected[16] = 0x7f; expected[18] = 0; expected[31] = 0xfe;
	CHECK(bt_qca_nvm_polled(file, n), "valid NVM edited");
	CHECK(memcmp(file, expected, n) == 0, "only sleep bits and baud changed; unknown tags preserved");
	CHECK(bt_qca_nvm_polled(file, n) && memcmp(file, expected, n) == 0, "editing is idempotent");
	memcpy(file + 4, original, n);
	file[0] = 4; file[1] = (uint8_t)n; file[2] = file[3] = 0;
	CHECK(bt_qca_identify(file, n + 4).kind == BT_QCA_NVM, "single-NVM combined envelope identified");
	CHECK(bt_qca_nvm_polled(file, n + 4) && memcmp(file + 4, expected, n) == 0, "wrapped tags edited");
	memcpy(file + 4, original, n);
	uint32_t fm = tlv(file + 4 + n, 3, 19);
	file[1] = (uint8_t)(n + fm);
	uint8_t saved_fm[23];
	memcpy(saved_fm, file + 4 + n, fm);
	CHECK(bt_qca_identify(file, n + fm + 4).kind == BT_QCA_NVM, "Bluetooth/FM combined envelope identified");
	CHECK(bt_qca_nvm_polled(file, n + fm + 4), "combined NVM edited");
	CHECK(!memcmp(file + 4, expected, n) && !memcmp(file + 4 + n, saved_fm, fm), "only Bluetooth tags edited, FM preserved");
	file[4 + n] = 2;
	CHECK(!bt_qca_nvm_polled(file, n + fm + 4), "duplicate Bluetooth block refused");
	file[4 + n] = 3; file[5 + n]++;
	CHECK(!bt_qca_nvm_polled(file, n + fm + 4), "truncated FM block refused");
}

static void
nvm_malformed(void)
{
	uint8_t before[64];
	for (unsigned size = 0; size < 32; size++) {
		memset(file, 0, 64);
		tlv(file, 2, 28);
		file[4] = 17; file[6] = 3; file[16] = 0xff;
		file[19] = 27; file[21] = 2; /* only one value byte fits */
		memcpy(before, file, 64);
		CHECK(!bt_qca_nvm_polled(file, size), "truncated file %u refused", size);
		CHECK(memcmp(before, file, 64) == 0, "no partial edit at size %u", size);
	}
	CHECK(!bt_qca_nvm_polled(file, 32), "tag over declared boundary refused");
	CHECK(memcmp(before, file, 64) == 0, "valid earlier tag not edited before later error");
	CHECK(!bt_qca_nvm_polled(NULL, 0), "NULL refused");
	tlv(file, 2, 12); memset(file + 4, 0, 12); file[4] = 17;
	CHECK(!bt_qca_nvm_polled(file, 16), "short transport tag refused");
	file[4] = 27;
	CHECK(!bt_qca_nvm_polled(file, 16), "empty sleep tag refused");
	tlv(file, 4, 4); memset(file + 4, 0, 4);
	CHECK(!bt_qca_nvm_polled(file, 8), "invalid wrapper refused");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "nvm_polled", nvm_polled }, { "nvm_malformed", nvm_malformed },
		{ "kinds", kinds }, { "segments", segments }, { "answered", answered }, { "answers", answers },
		{ "segment_bounds", segment_bounds }, { "segment_null", segment_null },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
