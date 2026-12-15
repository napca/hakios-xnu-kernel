/* Compatibility shims bridging dipper-xnu (mi8_*) to hakios-xnu-kernel (drivers/board/*). */
#include <libkern/libkern.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/board/audio.h>

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

const uint8_t *
redwood_wifi_file(const char *name, uint64_t *size)
{
	return hakios_image_file("fw", name, size, NULL);
}

void
redwood_wifi_radio_address(__unused const uint8_t mac[6])
{
}

bool
redwood_audio_claim_sink(__unused hakios_audio_sink_t sink)
{
	return true;
}

bool
redwood_audio_muted(void)
{
	uint32_t below = 0, gen = 0;
	bool muted = false;

	return hakios_audio_volume(&below, &muted, &gen) && muted;
}

extern int hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes);

int
redwood_ufs_size_named(const char *name, uint64_t *size)
{
	return hakios_ufs_read_partition(name, 0, NULL, 0, size);
}

int
redwood_ufs_read_named(const char *name, uint64_t offset, void *dst, uint64_t len)
{
	return hakios_ufs_read_partition(name, offset, (uint8_t *)dst, len, NULL);
}

bool
redwood_battery_temperature(__unused int32_t *deci_c)
{
	return false;
}

bool
redwood_cpu_temperature(__unused int32_t *deci_c)
{
	return false;
}

void
mi8_bt_stop(void)
{
}

void
RedwoodOLYHALStart(void)
{
}

bool
mi8_thermgov_last(__unused int *mc)
{
	return false;
}
