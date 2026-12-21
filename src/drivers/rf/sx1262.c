/*
 * Copyright (c) 2026 PenEngineering S.R.L
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file sx1262.c
 * @brief Semtech SX1262 LoRa transceiver driver (LoRa packet mode only)
 *
 * Datasheet DS.SX1261-2 Rev 2.2. Binds to the Zephyr "semtech,sx1262" node
 * (CONFIG_LORA must be off so Zephyr's own driver does not claim it).
 *
 * SPI (§8.3): mode 0. Every command waits for BUSY low first. Reads return
 * the status byte in the first NOP after the opcode/arguments, then data.
 *
 * RX is continuous (SetRx 0xFFFFFF) and stays armed between packets; recv()
 * blocks on the DIO1 interrupt for at most timeout_ms, then reads IRQ status
 * over SPI (so a missed edge only costs one timeout).
 */

#include "sx1262.h"
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>

LOG_MODULE_REGISTER(akira_sx1262, LOG_LEVEL_INF);

#define SX_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(semtech_sx1262)
BUILD_ASSERT(DT_NODE_EXISTS(SX_NODE), "CONFIG_AKIRA_SX1262 needs an okay semtech,sx1262 node");
BUILD_ASSERT(!DT_NODE_HAS_PROP(SX_NODE, antenna_enable_gpios),
	     "antenna-enable-gpios is not supported by this driver");

/* Commands (§11) */
#define CMD_SET_SLEEP              0x84
#define CMD_SET_STANDBY            0x80
#define CMD_SET_TX                 0x83
#define CMD_SET_RX                 0x82
#define CMD_SET_REGULATOR_MODE     0x96
#define CMD_CALIBRATE              0x89
#define CMD_CALIBRATE_IMAGE        0x98
#define CMD_SET_PA_CONFIG          0x95
#define CMD_WRITE_REGISTER         0x0D
#define CMD_READ_REGISTER          0x1D
#define CMD_WRITE_BUFFER           0x0E
#define CMD_READ_BUFFER            0x1E
#define CMD_SET_DIO_IRQ_PARAMS     0x08
#define CMD_GET_IRQ_STATUS         0x12
#define CMD_CLEAR_IRQ_STATUS       0x02
#define CMD_SET_DIO2_RF_SWITCH     0x9D
#define CMD_SET_DIO3_TCXO          0x97
#define CMD_SET_RF_FREQUENCY       0x86
#define CMD_SET_PACKET_TYPE        0x8A
#define CMD_SET_TX_PARAMS          0x8E
#define CMD_SET_MODULATION_PARAMS  0x8B
#define CMD_SET_PACKET_PARAMS      0x8C
#define CMD_SET_BUFFER_BASE        0x8F
#define CMD_GET_RX_BUFFER_STATUS   0x13
#define CMD_GET_PACKET_STATUS      0x14
#define CMD_GET_RSSI_INST          0x15
#define CMD_GET_DEVICE_ERRORS      0x17
#define CMD_CLEAR_DEVICE_ERRORS    0x07

#define STDBY_RC                   0x00
#define STDBY_XOSC                 0x01
#define SLEEP_WARM_START           0x04
#define PACKET_TYPE_LORA           0x01
#define REGULATOR_DCDC             0x01

/* IRQ bits (§13.3.1, table 13-29) */
#define IRQ_TX_DONE                BIT(0)
#define IRQ_RX_DONE                BIT(1)
#define IRQ_HEADER_ERR             BIT(5)
#define IRQ_CRC_ERR                BIT(6)
#define IRQ_TIMEOUT                BIT(9)
#define IRQ_USED                   (IRQ_TX_DONE | IRQ_RX_DONE | IRQ_HEADER_ERR | \
				    IRQ_CRC_ERR | IRQ_TIMEOUT)

/* Registers */
#define REG_TX_MODULATION          0x0889  /* §15.1 */
#define REG_RX_GAIN                0x08AC
#define REG_TX_CLAMP_CONFIG        0x08D8  /* §15.2 */

#define SX1262_MAX_PAYLOAD         255
#define SX1262_BUSY_TIMEOUT_MS     100
#define SX1262_TX_TIMEOUT_MS       3000
#define SX1262_RX_CONTINUOUS       0xFFFFFF

static const struct spi_dt_spec sx_spi =
	SPI_DT_SPEC_GET(SX_NODE, SPI_WORD_SET(8) | SPI_TRANSFER_MSB);
static const struct gpio_dt_spec sx_reset = GPIO_DT_SPEC_GET(SX_NODE, reset_gpios);
static const struct gpio_dt_spec sx_busy = GPIO_DT_SPEC_GET(SX_NODE, busy_gpios);
static const struct gpio_dt_spec sx_dio1 = GPIO_DT_SPEC_GET(SX_NODE, dio1_gpios);
static const struct gpio_dt_spec sx_rxen = GPIO_DT_SPEC_GET_OR(SX_NODE, rx_enable_gpios, {0});
static const struct gpio_dt_spec sx_txen = GPIO_DT_SPEC_GET_OR(SX_NODE, tx_enable_gpios, {0});

static struct {
	bool initialized;
	bool rx_armed;
	bool sleeping;
	uint32_t freq_hz;
	int8_t power_dbm;
	int16_t last_rssi;
	int8_t last_snr;
	struct gpio_callback dio1_cb;
	struct k_sem irq_sem;
} sx = {
	.freq_hz = CONFIG_AKIRA_SX1262_FREQUENCY_HZ,
	.power_dbm = CONFIG_AKIRA_SX1262_TX_POWER_DBM,
};

static void sx_dio1_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	k_sem_give(&sx.irq_sem);
}

/* ------------------------------------------------------------------ */
/* SPI                                                                 */
/* ------------------------------------------------------------------ */

static int sx_wait_busy(void)
{
	int64_t deadline = k_uptime_get() + SX1262_BUSY_TIMEOUT_MS;

	while (gpio_pin_get_dt(&sx_busy)) {
		if (k_uptime_get() > deadline) {
			LOG_ERR("BUSY stuck high");
			return -ETIMEDOUT;
		}
		k_busy_wait(50);
	}
	return 0;
}

/* One NSS-low transaction: hdr is sent, then data is sent (write) or read. */
static int sx_xfer(const uint8_t *hdr, size_t hlen, uint8_t *data, size_t dlen, bool read)
{
	int ret = sx_wait_busy();

	if (ret < 0) {
		return ret;
	}
	struct spi_buf txb[2] = {
		{ .buf = (void *)hdr, .len = hlen },
		{ .buf = read ? NULL : data, .len = dlen },
	};
	struct spi_buf_set tx = { .buffers = txb, .count = dlen ? 2 : 1 };

	if (!read) {
		return spi_write_dt(&sx_spi, &tx);
	}
	struct spi_buf rxb[2] = {
		{ .buf = NULL, .len = hlen },
		{ .buf = data, .len = dlen },
	};
	struct spi_buf_set rx = { .buffers = rxb, .count = 2 };

	return spi_transceive_dt(&sx_spi, &tx, &rx);
}

static int sx_cmd(uint8_t op, const uint8_t *args, size_t n)
{
	return sx_xfer(&op, 1, (uint8_t *)args, n, false);
}

/* Get* commands: opcode, status NOP, then n data bytes. */
static int sx_get(uint8_t op, uint8_t *out, size_t n)
{
	const uint8_t hdr[2] = { op, 0x00 };

	return sx_xfer(hdr, sizeof(hdr), out, n, true);
}

static int sx_write_reg(uint16_t addr, uint8_t val)
{
	const uint8_t hdr[3] = { CMD_WRITE_REGISTER, addr >> 8, addr & 0xFF };

	return sx_xfer(hdr, sizeof(hdr), &val, 1, false);
}

static int sx_read_reg(uint16_t addr, uint8_t *val)
{
	const uint8_t hdr[4] = { CMD_READ_REGISTER, addr >> 8, addr & 0xFF, 0x00 };

	return sx_xfer(hdr, sizeof(hdr), val, 1, true);
}

static int sx_standby(uint8_t mode)
{
	return sx_cmd(CMD_SET_STANDBY, &mode, 1);
}

static uint16_t sx_get_and_clear_irq(void)
{
	uint8_t b[2] = { 0 };

	sx_get(CMD_GET_IRQ_STATUS, b, 2);
	sx_cmd(CMD_CLEAR_IRQ_STATUS, b, 2);
	return sys_get_be16(b);
}

static void sx_rf_switch(bool rx, bool tx)
{
	if (sx_rxen.port) {
		gpio_pin_set_dt(&sx_rxen, rx);
	}
	if (sx_txen.port) {
		gpio_pin_set_dt(&sx_txen, tx);
	}
}

/* Wake from Sleep: NSS falling edge (any transaction), BUSY drops when ready. */
static int sx_wake(void)
{
	if (!sx.sleeping) {
		return 0;
	}
	const uint8_t nop[2] = { 0xC0, 0x00 }; /* GetStatus */
	struct spi_buf b = { .buf = (void *)nop, .len = sizeof(nop) };
	struct spi_buf_set s = { .buffers = &b, .count = 1 };

	spi_write_dt(&sx_spi, &s);
	sx.sleeping = false;
	return sx_wait_busy();
}

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

static int sx_bw_code(void)
{
	switch (CONFIG_AKIRA_SX1262_BANDWIDTH_KHZ) {
	case 125: return 0x04;
	case 250: return 0x05;
	case 500: return 0x06;
	default:  return -EINVAL;
	}
}

/* Low data rate optimisation: mandatory above 16.38 ms symbols (§6.1.1.4). */
static uint8_t sx_ldro(void)
{
	uint32_t tsym_us = (1000U << CONFIG_AKIRA_SX1262_SPREADING_FACTOR) /
			   CONFIG_AKIRA_SX1262_BANDWIDTH_KHZ;

	return tsym_us >= 16380U;
}

static int sx_set_packet_params(uint8_t len)
{
	const uint8_t p[6] = {
		CONFIG_AKIRA_SX1262_PREAMBLE_LEN >> 8, CONFIG_AKIRA_SX1262_PREAMBLE_LEN & 0xFF,
		0x00, /* explicit header */
		len,
		0x01, /* CRC on */
		0x00, /* standard IQ */
	};

	return sx_cmd(CMD_SET_PACKET_PARAMS, p, sizeof(p));
}

/* Image calibration bands (§9.2.1, table 9-2). */
static int sx_calibrate_image(uint32_t f)
{
	uint8_t b[2];

	if (f >= 902000000U) {
		b[0] = 0xE1; b[1] = 0xE9;
	} else if (f >= 863000000U) {
		b[0] = 0xD7; b[1] = 0xDB;
	} else if (f >= 779000000U) {
		b[0] = 0xC1; b[1] = 0xC5;
	} else if (f >= 470000000U) {
		b[0] = 0x75; b[1] = 0x81;
	} else {
		b[0] = 0x6B; b[1] = 0x6F;
	}
	return sx_cmd(CMD_CALIBRATE_IMAGE, b, 2);
}

static int sx_apply_frequency(uint32_t f)
{
	uint32_t rf = (uint32_t)(((uint64_t)f << 25) / 32000000U);
	uint8_t b[4];

	sys_put_be32(rf, b);
	int ret = sx_calibrate_image(f);

	return ret ? ret : sx_cmd(CMD_SET_RF_FREQUENCY, b, 4);
}

static int sx_apply_power(int8_t dbm)
{
	/* PA config for +22 dBm (§13.1.14 table 13-21); SetTxParams scales down. */
	const uint8_t b[2] = { (uint8_t)CLAMP(dbm, -9, 22), 0x04 /* 200 us ramp */ };

	return sx_cmd(CMD_SET_TX_PARAMS, b, 2);
}

static int sx_arm_rx(void)
{
	uint8_t t[3];
	int ret;

	sys_put_be24(SX1262_RX_CONTINUOUS, t);
	ret = sx_set_packet_params(SX1262_MAX_PAYLOAD);
	if (ret == 0) {
		sx_get_and_clear_irq();
		k_sem_reset(&sx.irq_sem);
		sx_rf_switch(true, false);
		ret = sx_cmd(CMD_SET_RX, t, 3);
	}
	sx.rx_armed = (ret == 0);
	return ret;
}

static int sx1262_init(void)
{
	int bw = sx_bw_code();
	int ret;

	if (bw < 0) {
		LOG_ERR("bandwidth %d kHz unsupported", CONFIG_AKIRA_SX1262_BANDWIDTH_KHZ);
		return bw;
	}
	if (!spi_is_ready_dt(&sx_spi) || !gpio_is_ready_dt(&sx_reset) ||
	    !gpio_is_ready_dt(&sx_busy) || !gpio_is_ready_dt(&sx_dio1)) {
		return -ENODEV;
	}
	gpio_pin_configure_dt(&sx_reset, GPIO_OUTPUT_ACTIVE);
	gpio_pin_configure_dt(&sx_busy, GPIO_INPUT);
	gpio_pin_configure_dt(&sx_dio1, GPIO_INPUT);
	if (sx_rxen.port) {
		gpio_pin_configure_dt(&sx_rxen, GPIO_OUTPUT_INACTIVE);
	}
	if (sx_txen.port) {
		gpio_pin_configure_dt(&sx_txen, GPIO_OUTPUT_INACTIVE);
	}
	k_sem_init(&sx.irq_sem, 0, 1);
	gpio_init_callback(&sx.dio1_cb, sx_dio1_isr, BIT(sx_dio1.pin));
	gpio_add_callback(sx_dio1.port, &sx.dio1_cb);

	k_msleep(1);
	gpio_pin_set_dt(&sx_reset, 0);
	k_msleep(5);
	sx.sleeping = false;
	sx.rx_armed = false;

	ret = sx_standby(STDBY_RC);
	if (ret) {
		return ret;
	}

#if DT_NODE_HAS_PROP(SX_NODE, dio3_tcxo_voltage)
	{
		/* delay in 15.625 us steps (§13.3.6) */
		uint32_t d = DT_PROP_OR(SX_NODE, tcxo_power_startup_delay_ms, 5) * 64U;
		const uint8_t b[4] = { DT_PROP(SX_NODE, dio3_tcxo_voltage), d >> 16, d >> 8, d };

		sx_cmd(CMD_SET_DIO3_TCXO, b, 4);
	}
#endif
	/* DC-DC needs the inductor of the reference design (Ebyte E22 has it). */
	const uint8_t reg = REGULATOR_DCDC;
	const uint8_t cal = 0x7F;
	const uint8_t zero2[2] = { 0, 0 };
	const uint8_t lora = PACKET_TYPE_LORA;

	sx_cmd(CMD_SET_REGULATOR_MODE, &reg, 1);
	/* The POR calibration fails on a TCXO clock: recalibrate now (§9.2.1). */
	sx_cmd(CMD_CALIBRATE, &cal, 1);
	/* XOSC_START_ERR is expected at POR with a TCXO (§13.3.6): clear it. */
	sx_cmd(CMD_CLEAR_DEVICE_ERRORS, zero2, 2);

	if (DT_PROP(SX_NODE, dio2_tx_enable)) {
		const uint8_t on = 1;

		sx_cmd(CMD_SET_DIO2_RF_SWITCH, &on, 1);
	}
	sx_cmd(CMD_SET_PACKET_TYPE, &lora, 1);
	ret = sx_apply_frequency(sx.freq_hz);
	if (ret) {
		return ret;
	}

	const uint8_t pa[4] = { 0x04, 0x07, 0x00, 0x01 }; /* SX1262, +22 dBm table */
	uint8_t v;

	sx_cmd(CMD_SET_PA_CONFIG, pa, 4);
	/* §15.2: raise the PA clamping threshold. */
	sx_read_reg(REG_TX_CLAMP_CONFIG, &v);
	sx_write_reg(REG_TX_CLAMP_CONFIG, v | 0x1E);
	sx_apply_power(sx.power_dbm);
	sx_cmd(CMD_SET_BUFFER_BASE, zero2, 2);

	const uint8_t mod[4] = { CONFIG_AKIRA_SX1262_SPREADING_FACTOR, (uint8_t)bw,
				 CONFIG_AKIRA_SX1262_CODING_RATE - 4, sx_ldro() };

	sx_cmd(CMD_SET_MODULATION_PARAMS, mod, 4);
	/* §15.1: TxModulation bit 2 is 0 only for 500 kHz LoRa. */
	sx_read_reg(REG_TX_MODULATION, &v);
	sx_write_reg(REG_TX_MODULATION, bw == 0x06 ? (v & ~BIT(2)) : (v | BIT(2)));
	if (DT_PROP(SX_NODE, rx_boosted)) {
		sx_write_reg(REG_RX_GAIN, 0x96);
	}

	const uint8_t irq[8] = { IRQ_USED >> 8, IRQ_USED & 0xFF,
				 IRQ_USED >> 8, IRQ_USED & 0xFF, 0, 0, 0, 0 };

	sx_cmd(CMD_SET_DIO_IRQ_PARAMS, irq, 8);
	gpio_pin_interrupt_configure_dt(&sx_dio1, GPIO_INT_EDGE_TO_ACTIVE);

	uint8_t err[2] = { 0 };

	ret = sx_get(CMD_GET_DEVICE_ERRORS, err, 2);
	if (ret) {
		return ret;
	}
	sx.initialized = true;
	LOG_INF("SX1262 up: %u Hz SF%d BW%d CR4/%d %d dBm, errors 0x%04x", sx.freq_hz,
		CONFIG_AKIRA_SX1262_SPREADING_FACTOR, CONFIG_AKIRA_SX1262_BANDWIDTH_KHZ,
		CONFIG_AKIRA_SX1262_CODING_RATE, sx.power_dbm, sys_get_be16(err));
	return 0;
}

static int sx1262_set_mode(radio_mode_t mode)
{
	int ret = sx_wake();

	if (ret) {
		return ret;
	}
	switch (mode) {
	case RADIO_MODE_RX:
		return sx_arm_rx();
	case RADIO_MODE_STANDBY:
		sx.rx_armed = false;
		sx_rf_switch(false, false);
		return sx_standby(STDBY_RC);
	case RADIO_MODE_SLEEP: {
		const uint8_t cfg = SLEEP_WARM_START;

		sx.rx_armed = false;
		sx_rf_switch(false, false);
		ret = sx_cmd(CMD_SET_SLEEP, &cfg, 1);
		sx.sleeping = (ret == 0);
		return ret;
	}
	default:
		return -ENOTSUP;
	}
}

static int sx1262_deinit(void)
{
	if (!sx.initialized) {
		return 0;
	}
	gpio_pin_interrupt_configure_dt(&sx_dio1, GPIO_INT_DISABLE);
	int ret = sx1262_set_mode(RADIO_MODE_SLEEP);

	sx.initialized = false;
	return ret;
}

static int sx1262_tx(const uint8_t *data, size_t len)
{
	uint8_t t[3];
	int ret;

	if (!sx.initialized) {
		return -ENODEV;
	}
	if (!data || len == 0 || len > SX1262_MAX_PAYLOAD) {
		return -EINVAL;
	}
	ret = sx_wake();
	if (ret) {
		return ret;
	}
	sx.rx_armed = false;
	sx_standby(STDBY_XOSC);
	sx_rf_switch(false, true);

	const uint8_t whdr[2] = { CMD_WRITE_BUFFER, 0x00 };

	sx_set_packet_params(len);
	sx_xfer(whdr, sizeof(whdr), (uint8_t *)data, len, false);
	sx_get_and_clear_irq();
	k_sem_reset(&sx.irq_sem);
	sys_put_be24(SX1262_TX_TIMEOUT_MS * 64U, t); /* 15.625 us steps */
	ret = sx_cmd(CMD_SET_TX, t, 3);
	if (ret == 0) {
		k_sem_take(&sx.irq_sem, K_MSEC(SX1262_TX_TIMEOUT_MS + 500));
		uint16_t irq = sx_get_and_clear_irq();

		ret = (irq & IRQ_TX_DONE) ? 0 : -ETIMEDOUT;
	}
	/* Chip falls back to STDBY_RC; the next recv() re-arms RX. */
	sx_rf_switch(false, false);
	if (ret) {
		LOG_WRN("TX failed: %d", ret);
	}
	return ret;
}

static int sx1262_rx(uint8_t *buf, size_t max_len, uint32_t timeout_ms)
{
	int ret;

	if (!sx.initialized) {
		return -ENODEV;
	}
	if (!buf || max_len == 0) {
		return -EINVAL;
	}
	if (!sx.rx_armed) {
		ret = sx_wake();
		ret = ret ? ret : sx_arm_rx();
		if (ret) {
			return ret;
		}
	}
	k_sem_take(&sx.irq_sem, K_MSEC(timeout_ms));

	uint16_t irq = sx_get_and_clear_irq();

	if (!(irq & IRQ_RX_DONE)) {
		return 0;
	}
	if (irq & (IRQ_CRC_ERR | IRQ_HEADER_ERR)) {
		LOG_DBG("RX dropped, irq 0x%04x", irq);
		return 0;
	}

	uint8_t st[2], ps[3];

	ret = sx_get(CMD_GET_RX_BUFFER_STATUS, st, 2);
	if (ret) {
		return ret;
	}
	if (st[0] == 0 || st[0] > max_len) {
		LOG_WRN("RX length %u, buffer %u", st[0], (unsigned)max_len);
		return 0;
	}

	const uint8_t rhdr[3] = { CMD_READ_BUFFER, st[1], 0x00 };

	ret = sx_xfer(rhdr, sizeof(rhdr), buf, st[0], true);
	if (ret) {
		return ret;
	}
	if (sx_get(CMD_GET_PACKET_STATUS, ps, 3) == 0) {
		sx.last_rssi = -(int16_t)ps[0] / 2;
		sx.last_snr = (int8_t)ps[1] / 4;
	}
	LOG_DBG("RX %u B, RSSI %d dBm, SNR %d dB", st[0], sx.last_rssi, sx.last_snr);
	return st[0];
}

static int sx1262_get_rssi(int16_t *rssi)
{
	uint8_t v;

	if (!sx.initialized || !sx.rx_armed) {
		return -ENODEV;
	}
	int ret = sx_get(CMD_GET_RSSI_INST, &v, 1);

	*rssi = -(int16_t)v / 2;
	return ret;
}

/* ------------------------------------------------------------------ */
/* radio_manager glue                                                  */
/* ------------------------------------------------------------------ */

static int ops_init(radio_handle_t *h)   { ARG_UNUSED(h); return sx1262_init(); }
static int ops_deinit(radio_handle_t *h) { ARG_UNUSED(h); return sx1262_deinit(); }
static int ops_send(radio_handle_t *h, const uint8_t *d, size_t l)
{
	ARG_UNUSED(h);
	return sx1262_tx(d, l);
}
static int ops_recv(radio_handle_t *h, uint8_t *b, size_t l, uint32_t t)
{
	ARG_UNUSED(h);
	return sx1262_rx(b, l, t);
}
static int ops_set_mode(radio_handle_t *h, radio_mode_t m)
{
	ARG_UNUSED(h);
	return sx.initialized ? sx1262_set_mode(m) : -ENODEV;
}
static int ops_get_rssi(radio_handle_t *h, int16_t *r) { ARG_UNUSED(h); return sx1262_get_rssi(r); }
static int ops_set_frequency(radio_handle_t *h, uint32_t hz)
{
	ARG_UNUSED(h);
	sx.freq_hz = hz;
	if (!sx.initialized) {
		return 0;
	}
	int ret = sx1262_set_mode(RADIO_MODE_STANDBY);

	return ret ? ret : sx_apply_frequency(hz);
}
static int ops_set_power(radio_handle_t *h, int8_t dbm)
{
	ARG_UNUSED(h);
	sx.power_dbm = dbm;
	return sx.initialized ? sx_apply_power(dbm) : 0;
}
static int ops_get_max_payload(radio_handle_t *h, size_t *max_len)
{
	ARG_UNUSED(h);
	*max_len = SX1262_MAX_PAYLOAD;
	return 0;
}

static const radio_ops_t sx1262_ops = {
	.init            = ops_init,
	.deinit          = ops_deinit,
	.send            = ops_send,
	.recv            = ops_recv,
	.set_mode        = ops_set_mode,
	.get_rssi        = ops_get_rssi,
	.set_frequency   = ops_set_frequency,
	.set_power       = ops_set_power,
	.get_max_payload = ops_get_max_payload,
};

static radio_handle_t sx1262_handle = {
	.type         = RADIO_TYPE_SUBGHZ,
	.name         = "SX1262",
	.capabilities = RADIO_CAP_TX | RADIO_CAP_RX | RADIO_CAP_LOW_POWER |
			RADIO_CAP_BAND_SUBGHZ | RADIO_CAP_MOD_LORA,
	.ops          = &sx1262_ops,
	/* Static init: the entropy path may lock it before registration. */
	.lock         = Z_MUTEX_INITIALIZER(sx1262_handle.lock),
};

radio_handle_t *sx1262_get_handle(void)
{
	return &sx1262_handle;
}

static int sx1262_auto_register(void)
{
	int ret = radio_manager_register(&sx1262_handle);

	if (ret < 0 && ret != -EALREADY) {
		LOG_ERR("Failed to register SX1262: %d", ret);
		return ret;
	}
	return 0;
}

SYS_INIT(sx1262_auto_register, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#if defined(CONFIG_AKIRA_SX1262_ENTROPY)
#include <zephyr/drivers/entropy.h>

#define REG_RNG_BASE   0x0819  /* RandomNumberGen[0..3], §12.1 */
/* Not in the datasheet; Semtech's reference driver turns these off so the
 * RNG samples receiver noise rather than any incoming signal. */
#define REG_ANA_LNA    0x08E2
#define REG_ANA_MIXER  0x08E5

static int sx_entropy_get(const struct device *dev, uint8_t *buf, uint16_t len)
{
	ARG_UNUSED(dev);
	if (k_is_pre_kernel()) {
		return -EAGAIN; /* xoshiro's PRE_KERNEL seed attempt; it retries later */
	}
	k_mutex_lock(&sx1262_handle.lock, K_FOREVER);

	/* Keys may be generated before the mesh brings the radio up. */
	int ret = sx.initialized ? sx_wake() : sx1262_init();
	bool was_rx = sx.rx_armed;
	uint8_t lna = 0, mix = 0, t[3];
	uint32_t prev = 0;

	sys_put_be24(SX1262_RX_CONTINUOUS, t);
	if (!ret) ret = sx_standby(STDBY_RC);
	if (!ret) ret = sx_read_reg(REG_ANA_LNA, &lna);
	if (!ret) ret = sx_read_reg(REG_ANA_MIXER, &mix);
	bool saved = !ret;

	if (!ret) ret = sx_write_reg(REG_ANA_LNA, lna & ~BIT(0));
	if (!ret) ret = sx_write_reg(REG_ANA_MIXER, mix & ~BIT(7));
	if (!ret) ret = sx_cmd(CMD_SET_RX, t, 3);

	const uint8_t hdr[4] = { CMD_READ_REGISTER, REG_RNG_BASE >> 8, REG_RNG_BASE & 0xFF, 0 };

	while (!ret && len) {
		uint32_t w;
		size_t n = MIN(len, sizeof(w));

		ret = sx_xfer(hdr, sizeof(hdr), (uint8_t *)&w, sizeof(w), true);
		/* Stuck-output check: a repeated or all-0/1 word means no noise. */
		if (!ret && (w == prev || w == 0 || w == UINT32_MAX)) {
			ret = -EIO;
		}
		memcpy(buf, &w, n);
		buf += n;
		len -= n;
		prev = w;
	}

	sx_standby(STDBY_RC);
	if (saved) {
		sx_write_reg(REG_ANA_LNA, lna);
		sx_write_reg(REG_ANA_MIXER, mix);
	}
	if (was_rx) {
		sx_arm_rx();
	}
	k_mutex_unlock(&sx1262_handle.lock);
	return ret;
}

static DEVICE_API(entropy, sx_entropy_api) = {
	.get_entropy = sx_entropy_get,
};

DEVICE_DT_DEFINE(SX_NODE, NULL, NULL, NULL, NULL, POST_KERNEL,
		 CONFIG_ENTROPY_INIT_PRIORITY, &sx_entropy_api);
#endif
