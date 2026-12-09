/* The exact test-image kill switch: even a writable GPT logdump is never accessed. */
#define HAKIOS_LOADER_NO_RAW_LOG 1
#define main legacy_raw_log_test_main
#include "loader_log_partition_test.c"
#undef main

static void
no_raw_logs(void)
{
	static uint8_t before[PARTS][BLOCKS * 4096];
	phone();
	kernel_said();
	for (unsigned i = 0; i < PARTS; i++) {
		memset(parts[i].bytes, 0xa5 + i, sizeof(parts[i].bytes));
		/* Includes a live ext4 superblock on the misleadingly named GPT partition. */
		parts[i].bytes[1024 + 56] = 0x53;
		parts[i].bytes[1024 + 57] = 0xef;
		memcpy(before[i], parts[i].bytes, sizeof(before[i]));
	}
	CHECK(find_log_partition() == NULL, "the image forbids a raw logging target");
	write_logs(klog, 64);
	flush_log();
	CHECK(staged_len != 0 && kernel_part_len != 0, "RAM log staging still works");
	CHECK(strstr(said, "== KERNEL LOG ==") != NULL, "console fallback still works");
	for (unsigned i = 0; i < PARTS; i++) {
		CHECK(parts[i].reads == 0 && parts[i].writes == 0 && parts[i].flushes == 0,
		    "partition %u has no raw I/O", i);
		CHECK(memcmp(before[i], parts[i].bytes, sizeof(before[i])) == 0, "partition %u is unchanged", i);
	}
	CHECK(handles_given == 0, "no partition handles retained");
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		puts("no_raw_logs");
		return 0;
	}
	if (strcmp(argv[1], "no_raw_logs") != 0) return 2;
	no_raw_logs();
	fprintf(stderr, "no_raw_logs %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
