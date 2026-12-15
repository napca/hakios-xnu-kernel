/* Imported reader adapter tested separately: its fallback is NOT part of firmware_probe. */
#include "fakekernel.h"
#include "firmware_fixture.h"
#include <sched.h>

static int failures;
static unsigned allocations, frees, fallback_calls;
static int size_error;
static bool fail_alloc, fallback_on;
static uint8_t fallback_data[60];
static void *slurp_data;
static size_t slurp_size;
static _Thread_local bool reader_locked, contender;
static bool concurrent_io;
static unsigned active_io, peak_io, lock_attempted;
static pthread_barrier_t readers_ready;
static pthread_mutex_t callback_gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t callback_wake = PTHREAD_COND_INITIALIZER;
static bool callback_entered;
#define CHECK(c, ...) do { if (!(c)) { __atomic_fetch_add(&failures, 1, __ATOMIC_RELAXED); fprintf(stderr, "FAIL %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void reader_lock(struct fake_lock *lock) {
	if (contender) { __atomic_store_n(&lock_attempted, 1, __ATOMIC_RELEASE); }
	pthread_mutex_lock(&lock->mutex);
	reader_locked = true;
}
static void reader_unlock(struct fake_lock *lock) {
	reader_locked = false;
	pthread_mutex_unlock(&lock->mutex);
}

static void *reader_alloc(size_t size) {
	allocations++;
	if (fail_alloc) { return NULL; }
	CHECK(slurp_data == NULL, "one slurp outstanding");
	slurp_size = size;
	return slurp_data = malloc(size);
}
static void reader_free(void *p, size_t size) {
	CHECK(p != NULL && p == slurp_data && size == slurp_size, "exact slurp allocation freed once");
	slurp_data = NULL;
	frees++;
	free(p);
}
static void say(const char *format __unused, ...) {}
#undef kalloc_data
#undef kfree_data
#define kalloc_data(size, flags) reader_alloc(size)
#define kfree_data(ptr, size) reader_free(ptr, size)
#undef lck_mtx_lock
#undef lck_mtx_unlock
#define lck_mtx_lock(lock) reader_lock(lock)
#define lck_mtx_unlock(lock) reader_unlock(lock)
#include "board/mi8_firmware.h"

int redwood_ufs_size_named(const char *name, uint64_t *bytes) {
	CHECK(strcmp(name, "modem") == 0, "only modem mapping");
	*bytes = FIX_BYTES;
	return size_error;
}
int redwood_ufs_read_named(const char *name, uint64_t off, void *dst, uint64_t len) {
	unsigned active = __atomic_add_fetch(&active_io, 1, __ATOMIC_SEQ_CST);
	unsigned peak = __atomic_load_n(&peak_io, __ATOMIC_SEQ_CST);
	while (active > peak && !__atomic_compare_exchange_n(&peak_io, &peak, active, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
	CHECK(reader_locked && active == 1, "FAT I/O is inside the adapter's single context lock");
	CHECK(strcmp(name, "modem") == 0, "only modem bytes");
	if (concurrent_io) { sched_yield(); }
	int error = disk_read(NULL, off, dst, len);
	__atomic_sub_fetch(&active_io, 1, __ATOMIC_SEQ_CST);
	return error;
}
const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *bytes, int *disk_out __unused) {
	fallback_calls++;
	CHECK(strcmp(dir, "fw") == 0, "historical fw fallback directory");
	if (!fallback_on || strcmp(name, "firmware.bin") != 0) { return NULL; }
	*bytes = sizeof(fallback_data);
	return fallback_data;
}

static void
valid(void)
{
	struct fs_file f;
	uint8_t b[FIX_SECTOR];
	memset(&f, 0xa5, sizeof(f));
	CHECK(fs_mount() && fs_lookup("image/adsp.mdt", &f) && f.img_data == NULL && f.first == 3, "FAT result initializes image pointer");
	CHECK(fs_file_read(&f, 0, b, f.size) == 0 && memcmp(b, cluster(3), f.size) == 0, "FAT reader in adapter");
	CHECK(fs_dir_find(2, "modem.mdt", &f, NULL) && f.img_data == NULL && f.first == 4, "directory result initializes every field");
	uint32_t size = 123;
	uint8_t *data = fs_slurp("image/mba.mbn", &size);
	CHECK(data != NULL && size == 8192 && data[0] == 5 && data[4096] == 6, "whole slurp");
	if (data) { reader_free(data, size); }
	CHECK(fallback_calls == 0, "valid FAT never asks fallback");
}
static void
fallback(void)
{
	struct fs_file f;
	uint8_t b[60];
	size_error = ENOENT; fallback_on = true;
	memset(fallback_data, 0x6d, sizeof(fallback_data));
	CHECK(fs_lookup("image/firmware.bin", &f) && !fs.ok && fs.cluster_bytes == 0 && f.img_data == fallback_data, "image fallback without geometry");
	CHECK(fs_file_read(&f, 0, b, sizeof(b)) == 0 && b[0] == 0x6d, "fallback before division/geometry");
	CHECK(fs_file_read(&f, UINT64_MAX, b, 1) == EINVAL && fs_file_read(&f, 1, b, UINT64_MAX) == EINVAL, "fallback bounds without addition overflow");
	CHECK(fs_file_read(&f, f.size, NULL, 0) == 0, "empty EOF fallback read");
	uint32_t size = 0;
	uint8_t *data = fs_slurp("image/firmware.bin", &size);
	CHECK(data != NULL && size == sizeof(b) && data[59] == 0x6d, "slurp fallback");
	if (data) { reader_free(data, size); }
	CHECK(disk_reads == 0, "no unvalidated storage I/O");
}
static void
read_failure(void)
{
	uint32_t size = 123;
	disk_fail_at = 5;
	CHECK(fs_slurp("image/adsp.mdt", &size) == NULL && size == 0 && allocations == 1 && frees == 1, "failed file read frees allocation and clears size");
	CHECK(fallback_calls == 0, "file failure on mounted FAT not hidden by fallback");
}
static void
allocation_failure(void)
{
	uint32_t size = 123;
	fail_alloc = true;
	CHECK(fs_slurp("image/adsp.mdt", &size) == NULL && size == 0 && allocations == 1 && frees == 0, "allocation refusal safe");
}
static void
mount_retry(void)
{
	struct fs_file f;
	disk_fail_at = 2;
	CHECK(!fs_lookup("image/adsp.mdt", &f) && !fs.ok && allocations == 0, "failed FAT read owns no dynamic allocation");
	disk_fail_at = 0;
	CHECK(fs_lookup("image/adsp.mdt", &f) && fs.ok && f.img_data == NULL, "clean retry after failed mount");
}
static void
failure_output(void)
{
	struct fs_file f;
	memset(&f, 0xa5, sizeof(f));
	CHECK(!fs_lookup("image/missing.bin", &f) && f.size == 0 && f.first == 0 && f.img_data == NULL && !f.dir, "missing file clears output");
	uint32_t size = 123;
	CHECK(fs_slurp("image/missing.bin", &size) == NULL && size == 0, "failed lookup clears slurp size");
	put32(cluster(2) + 28, (16u << 20) + 1);
	CHECK(fs_slurp("image/adsp.mdt", &size) == NULL && allocations == 0, "slurp capped at 16 MiB");
	CHECK(fs_slurp("image/adsp.mdt", NULL) == NULL, "null size rejected");
}
static void
limited_slurp(void)
{
	uint32_t size = 123;
	CHECK(fs_slurp_limit("image/mba.mbn", &size, 8191) == NULL && size == 0 && allocations == 0,
	    "per-consumer cap applied before allocation");
	CHECK(fs_slurp_limit("image/adsp.mdt", &size, 0) == NULL && size == 0 && allocations == 0,
	    "zero cap refuses every nonempty file");
	uint8_t *data = fs_slurp_limit("image/adsp.mdt", &size, FIX_MDT);
	CHECK(data != NULL && size == FIX_MDT && allocations == 1, "exact metadata cap permitted");
	if (data) { reader_free(data, size); }
	put32(cluster(2) + 28, (16u << 20) + 1);
	CHECK(fs_slurp_limit("image/adsp.mdt", &size, UINT32_MAX) == NULL && size == 0 && allocations == 1,
	    "per-consumer override cannot bypass global cap");
	CHECK(fallback_calls == 0, "cap refusal does not select fallback");
}
static unsigned entries_seen;
static void each_entry(const uint8_t *entry __unused) { entries_seen++; }
static void
directory_listing(void)
{
	CHECK(fs_dir_find(2, NULL, NULL, each_entry) && entries_seen == 7, "listing uses shared validated reader");
}

static void *parallel_reader(void *arg) {
	const char *path = (uintptr_t)arg & 1 ? "image/mba.mbn" : "image/adsp.mdt";
	uint8_t b[2 * FIX_SECTOR];
	struct fs_file f;

	pthread_barrier_wait(&readers_ready);
	for (unsigned i = 0; i < 64; i++) {
		bool found = fs_lookup(path, &f);
		CHECK(found && f.img_data == NULL, "parallel lookup from shared FAT");
		if (!found) { break; }
		CHECK(fs_file_read(&f, 0, b, f.size) == 0 && memcmp(b, cluster(f.first), f.size) == 0,
		    "parallel full read preserves its directory/chain/data");
		CHECK(fs_file_read(&f, 7, b, 37) == 0 && memcmp(b, cluster(f.first) + 7, 37) == 0, "parallel prefix read");
	}
	return NULL;
}
static void
concurrent_readers(void)
{
	pthread_t threads[4];
	concurrent_io = true;
	pthread_barrier_init(&readers_ready, NULL, 4);
	for (uintptr_t i = 0; i < 4; i++) { CHECK(pthread_create(&threads[i], NULL, parallel_reader, (void *)i) == 0, "reader created"); }
	for (unsigned i = 0; i < 4; i++) { pthread_join(threads[i], NULL); }
	pthread_barrier_destroy(&readers_ready);
	CHECK(peak_io == 1 && active_io == 0 && fallback_calls == 0, "parallel mount/traversal stays serialized with no fallback");
}

static void checked_entry(const uint8_t *entry) {
	uint8_t saved[32];
	memcpy(saved, entry, sizeof(saved));
	CHECK(reader_locked, "callback has the context lock and a temporary entry");
	if (entries_seen++ == 0) {
		pthread_mutex_lock(&callback_gate);
		callback_entered = true;
		pthread_cond_signal(&callback_wake);
		pthread_mutex_unlock(&callback_gate);
		while (!__atomic_load_n(&lock_attempted, __ATOMIC_ACQUIRE)) { sched_yield(); }
		unsigned before = disk_reads;
		for (unsigned i = 0; i < 32; i++) { sched_yield(); }
		CHECK(disk_reads == before && memcmp(saved, entry, sizeof(saved)) == 0, "contending lookup cannot replace callback scratch");
	}
}
static void *callback_contender(void *arg __unused) {
	struct fs_file f;
	pthread_mutex_lock(&callback_gate);
	while (!callback_entered) { pthread_cond_wait(&callback_wake, &callback_gate); }
	pthread_mutex_unlock(&callback_gate);
	contender = true;
	CHECK(fs_lookup("image/modem.mdt", &f) && f.first == 4 && f.img_data == NULL, "lookup after listing releases lock");
	return NULL;
}
static void
callback_serialization(void)
{
	pthread_t thread;
	CHECK(pthread_create(&thread, NULL, callback_contender, NULL) == 0, "contending reader created");
	CHECK(fs_dir_find(2, NULL, NULL, checked_entry) && entries_seen == 7, "listing callbacks retain coherent entry bytes");
	pthread_join(thread, NULL);
	CHECK(peak_io == 1 && active_io == 0, "callback and later reader share the context lock");
}
static void
directory_failure(void)
{
	struct fs_file f;
	memset(&f, 0xa5, sizeof(f));
	CHECK(!fs_dir_find(2, "missing.bin", &f, NULL) && f.img_data == NULL && f.size == 0 && f.first == 0 && !f.dir,
	    "failed directory lookup initializes every result field");
	CHECK(!fs_dir_find(UINT32_MAX, NULL, NULL, each_entry) && entries_seen == 0, "invalid directory invokes no callback");
	/* A listing's callback is an observation, not proof the as-yet unread suffix validates. */
	for (unsigned i = 224; i < FIX_SECTOR; i += 32) { cluster(2)[i] = 0xe5; }
	link_cluster(2, 2);
	fs.fat_cached = false; /* The fixture changed after the earlier lookup cached FAT sector 0. */
	CHECK(!fs_dir_find(2, NULL, NULL, each_entry) && entries_seen == 7, "cycle fails scan after bounded partial listing");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } cases[] = {
		{ "valid", valid }, { "fallback", fallback }, { "read_failure", read_failure },
		{ "allocation_failure", allocation_failure }, { "mount_retry", mount_retry },
		{ "failure_output", failure_output }, { "directory_listing", directory_listing },
		{ "concurrent_readers", concurrent_readers }, { "callback_serialization", callback_serialization },
		{ "directory_failure", directory_failure }, { "limited_slurp", limited_slurp },
	};
	if (argc == 1) {
		for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) { puts(cases[i].name); }
		return 0;
	}
	fixture();
	bool ran = false;
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		if (strcmp(argv[1], cases[i].name) == 0) { cases[i].run(); ran = true; }
	}
	CHECK(slurp_data == NULL && disk_invalid == 0, "no live slurp allocation or out-of-bounds backing read");
	free(disk);
	fprintf(stderr, "%-28s %s\n", argv[1], failures || !ran ? "FAILED" : "ok");
	return !ran ? 2 : failures ? 1 : 0;
}
