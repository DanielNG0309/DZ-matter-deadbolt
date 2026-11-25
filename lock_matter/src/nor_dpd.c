/*
 * The on-board PY25Q64HA NOR is unused (its DTS node is disabled), so no driver ever puts it in
 * deep power-down: left in standby it cost 12 uA of the idle floor (PPK2, 2026-10-29). Send it
 * the deep power-down command (0xB9) once at boot.
 */

#include <zephyr/drivers/spi.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(nor_dpd, LOG_LEVEL_INF);

static int nor_dpd_init(void)
{
	const struct spi_dt_spec nor =
		SPI_DT_SPEC_GET(DT_NODELABEL(py25q64), SPI_WORD_SET(8) | SPI_TRANSFER_MSB);
	const uint8_t cmd = 0xB9;
	const struct spi_buf buf = { .buf = (void *)&cmd, .len = 1 };
	const struct spi_buf_set tx = { .buffers = &buf, .count = 1 };
	int err;

	if (!spi_is_ready_dt(&nor)) {
		LOG_ERR("NOR SPI bus not ready");
		return 0;
	}

	err = spi_write_dt(&nor, &tx);
	if (err) {
		LOG_ERR("NOR deep power-down failed: %d", err);
	}

	return 0;
}

SYS_INIT(nor_dpd_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
