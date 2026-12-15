/* Production shared XO owner + command DB + RSC model; no hardware. */
#include "fakekernel.h"
#include "rsc_model.h"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "cmd_db_image.h"
static struct hakios_board test_board;
static const struct hakios_board *clock_board(void) { return &test_board; }
#define hakios_board() clock_board()
static unsigned maps, unmaps;
static unsigned sleeping_waits;
static void clock_delay(uint32_t interval, uint32_t scale)
{
	sleeping_waits++;
	delay_for_interval(interval, scale);
}
static bool map_failure;
uint32_t hakios_test_rd(vm_offset_t at) { return rsc_model_rd(at); }
void hakios_test_wr(vm_offset_t at, uint32_t value) { rsc_model_wr(at, value); }
vm_offset_t ml_io_map(vm_offset_t at, vm_size_t size __unused) { maps++; return map_failure ? 0 : at; }
vm_offset_t ml_io_map_wcomb(vm_offset_t at __unused, vm_size_t size __unused) { maps++; return map_failure ? 0 : (vm_offset_t)DB; }
void ml_io_unmap(vm_offset_t at __unused, vm_size_t size __unused) { unmaps++; }
#define delay_for_interval clock_delay
#include "board/soc.c"
#undef delay_for_interval
#undef hakios_board
#undef printf

static int failures;
#define CHECK(c, why) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, why); failures++; } } while (0)
static void setup(void)
{
	board = "phone-video";
	test_board = *hakios_board();
	test_board.soc = "sdm845";
	test_board.rpmh.cmd_db_size = SIZE;
	rsc.base = test_board.rpmh.rsc + test_board.rpmh.tcs_offset;
	rsc.irq_enable = 6;
	fake_delay_divisor = 100;
	empty();
	const struct resource xo[] = { { "xo.lvl", 0x30080, NULL, 0 } };
	slave(0, CMD_DB_ARC, xo, 1);
}
static void aggregate(void)
{
	setup();
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, true, false), "ADSP acquire");
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, true, false), "duplicate acquire idempotent");
	CHECK(hakios_xo_vote(HAKIOS_XO_WIFI, true, false), "second owner");
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, false, false), "release only ADSP");
	CHECK(rsc.sends == 1 && rsc.sent[0].address == 0x30080 && rsc.sent[0].data == 3, "one ARC active vote, not rail index");
	CHECK(hakios_xo_vote(HAKIOS_XO_WIFI, false, false), "last owner releases");
	CHECK(hakios_xo_vote(HAKIOS_XO_WIFI, false, false), "duplicate release idempotent");
	CHECK(rsc.sends == 2 && rsc.sent[1].data == 0 && xo_users == 0, "one OFF after last owner only");
}
static void failed_votes(void)
{
	setup();
	rsc.deaf = true;
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, false) && xo_users != 0 && xo_uncertain, "uncertain acquire retains cleanup ownership");
	rsc.deaf = false;
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, true, false) && !xo_uncertain && rsc.sends == 2, "same owner retries uncertain ON");
	rsc.deaf = true;
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, false, false) && xo_users != 0, "failed OFF retains owner");
	rsc.deaf = false;
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, false, false) && xo_users == 0 && rsc.sends == 4, "OFF retry succeeds");
}
static void busy(void)
{
	setup();
	rsc.busy = true;
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, false) && rsc.writes == 0, "busy TCS never overwritten");
	rsc.busy = false;
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, false, false), "uncertain busy acquire can be cleaned up");
}
static void invalid(void)
{
	setup();
	CHECK(!hakios_xo_vote(HAKIOS_XO_CLIENTS, true, false), "invalid owner");
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, true), "no panic acquisition");
	DB->slave[0].id = CMD_DB_VRM;
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, false) && rsc.writes == 0, "non-ARC impostor rejected");
	DB->slave[0].id = CMD_DB_ARC;
	DB->slave[0].header_offset = SIZE;
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, false) && rsc.writes == 0, "malformed DB bounds");
	empty();
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, false) && rsc.writes == 0, "missing XO rejected");
}
static void mapping_failure(void)
{
	setup();
	map_failure = true;
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, false) && xo_users == 0, "mapping failure does not acquire");
	map_failure = false;
	test_board.soc = "other";
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, true, false), "unqualified SoC not touched");
	test_board.soc = "sdm845";
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, true, false), "retry after failed mapping");
}
static void panic_release(void)
{
	setup();
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, true, false), "acquire before panic");
	unsigned before = maps;
	/* Holding the normal mutex proves panic does not take it. */
	lck_mtx_lock(&hakios_rsc_lock);
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, false, true), "panic release with cached mapping");
	lck_mtx_unlock(&hakios_rsc_lock);
	CHECK(maps == before && xo_users == 0 && rsc.sent[1].data == 0, "no panic mappings, owner released");
}
static void panic_timeout(void)
{
	setup();
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, true, false), "acquire before panic");
	rsc.deaf = true;
	unsigned before_maps = maps, before_waits = sleeping_waits;
	lck_mtx_lock(&hakios_rsc_lock);
	CHECK(!hakios_xo_vote(HAKIOS_XO_ADSP, false, true) && xo_users != 0, "panic timeout retains cleanup owner");
	rsc.deaf = false;
	CHECK(hakios_xo_vote(HAKIOS_XO_ADSP, false, true), "panic OFF can be retried");
	lck_mtx_unlock(&hakios_rsc_lock);
	CHECK(maps == before_maps && sleeping_waits == before_waits, "panic timeout uses spin waits, no sleeping or mapping");
}
static pthread_barrier_t owners_ready;
static void *owner_thread(void *argument)
{
	enum hakios_xo_client owner = (enum hakios_xo_client)(uintptr_t)argument;
	if (!hakios_xo_vote(owner, true, false)) abort();
	pthread_barrier_wait(&owners_ready);
	if (!hakios_xo_vote(owner, false, false)) abort();
	return NULL;
}
static void concurrent_owners(void)
{
	setup();
	pthread_t threads[HAKIOS_XO_CLIENTS];
	pthread_barrier_init(&owners_ready, NULL, HAKIOS_XO_CLIENTS);
	for (unsigned i = 0; i < HAKIOS_XO_CLIENTS; i++) CHECK(!pthread_create(&threads[i], NULL, owner_thread, (void *)(uintptr_t)i), "owner thread");
	for (unsigned i = 0; i < HAKIOS_XO_CLIENTS; i++) pthread_join(threads[i], NULL);
	pthread_barrier_destroy(&owners_ready);
	CHECK(rsc.sends == 2 && rsc.sent[0].data == 3 && rsc.sent[1].data == 0 && xo_users == 0, "concurrent owners aggregate one ON and one final OFF");
}
int main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } cases[] = {
		{ "aggregate", aggregate }, { "failed_votes", failed_votes }, { "busy", busy },
		{ "invalid", invalid }, { "mapping_failure", mapping_failure }, { "panic_release", panic_release },
		{ "panic_timeout", panic_timeout }, { "concurrent_owners", concurrent_owners }
	};
	if (argc < 2) { for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) puts(cases[i].name); return 0; }
	for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) if (strcmp(argv[1], cases[i].name) == 0) {
		cases[i].run();
		CHECK(rsc.elsewhere == 0 && rsc.changed_while_sent == 0 && rsc.irq_enable == 6 && canary_whole(), "RSC ownership and DB bounds preserved");
		fprintf(stderr, "%s %s\n", argv[1], failures ? "FAILED" : "ok");
		return failures != 0;
	}
	return 2;
}
