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
#define CMD_GET_STATUS             0xC0
#define SPI_NOP                    0x00  /* status/padding byte (§8.3.1) */

#define STDBY_RC                   0x00
#define STDBY_XOSC                 0x01
#define SLEEP_WARM_START           0x04
#define PACKET_TYPE_LORA           0x01
#define REGULATOR_DCDC             0x01
#define CALIBRATE_ALL              0x7F  /* all blocks (§13.1.12) */
#define DIO2_RF_SWITCH_ON          0x01
#define BUFFER_BASE_ADDR           0x00  /* TX and RX both start at 0 */

/* LoRa modulation/packet params (§13.4.5, §13.4.6) */
#define LORA_BW_125                0x04
#define LORA_BW_250                0x05
#define LORA_BW_500                0x06
#define LORA_CR_DENOM_OFFSET       4     /* code = denominator - 4 */
#define LORA_HEADER_EXPLICIT       0x00
#define LORA_CRC_ON                0x01
#define LORA_IQ_STANDARD           0x00
#define LORA_LDRO_TSYM_US          16380 /* LDRO mandatory above (§6.1.1.4) */
#define LORA_TSYM_SCALE_US_KHZ     1000  /* Tsym[us] = 2^SF * 1000 / BW[kHz] */

/* PA (§13.1.14 table 13-21, SX1262 +22 dBm row) and TX params (§13.4.4) */
#define PA_DUTY_CYCLE_22DBM        0x04
#define PA_HP_MAX_22DBM            0x07
#define PA_DEVICE_SX1262           0x00
#define PA_LUT                     0x01
#define TX_POWER_MIN_DBM           (-9)
#define TX_POWER_MAX_DBM           22
#define TX_RAMP_200US              0x04

/* RF frequency (§13.4.1): RfFreq = f * 2^25 / F_XTAL */
#define SX1262_XTAL_HZ             32000000U
#define SX1262_FREQ_STEP_SHIFT     25
/* Timeouts/delays count 15.625 us steps (§13.1.4) */
#define SX1262_STEPS_PER_MS        64U
#define PKT_STATUS_RSSI_DIV        2     /* RssiPkt = -val/2 dBm (§13.5.3) */
#define PKT_STATUS_SNR_DIV         4     /* SnrPkt = val/4 dB */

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
#define TX_MOD_NOT_BW500           BIT(2)  /* §15.1: clear only for 500 kHz */
#define TX_CLAMP_MASK              0x1E    /* §15.2 workaround value */
#define RX_GAIN_BOOSTED            0x96    /* §9.6 */

#define SX1262_MAX_PAYLOAD         255
#define SX1262_BUSY_TIMEOUT_MS     100
#define SX1262_BUSY_POLL_US        50
#define SX1262_TX_TIMEOUT_MS       3000
#define SX1262_TX_WAIT_MARGIN_MS   500     /* host wait beyond the chip timeout */
#define SX1262_RX_CONTINUOUS       0xFFFFFF
#define SX1262_RESET_PULSE_MS      1       /* NRESET low >100 us (§8.1) */
#define SX1262_RESET_WAIT_MS       5
#define SX1262_TCXO_DELAY_MS_DEF   5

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
		k_busy_wait(SX1262_BUSY_POLL_US);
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
	const uint8_t hdr[2] = { op, SPI_NOP };

	return sx_xfer(hdr, sizeof(hdr), out, n, true);
}

static int sx_write_reg(uint16_t addr, uint8_t val)
{
	const uint8_t hdr[3] = { CMD_WRITE_REGISTER, addr >> 8, addr & 0xFF };

	return sx_xfer(hdr, sizeof(hdr), &val, sizeof(val), false);
}

static int sx_read_reg(uint16_t addr, uint8_t *val)
{
	const uint8_t hdr[4] = { CMD_READ_REGISTER, addr >> 8, addr & 0xFF, SPI_NOP };

	return sx_xfer(hdr, sizeof(hdr), val, sizeof(*val), true);
}

static int sx_standby(uint8_t mode)
{
	return sx_cmd(CMD_SET_STANDBY, &mode, sizeof(mode));
}

static uint16_t sx_get_and_clear_irq(void)
{
	uint8_t b[2] = { 0 };

	sx_get(CMD_GET_IRQ_STATUS, b, sizeof(b));
	sx_cmd(CMD_CLEAR_IRQ_STATUS, b, sizeof(b));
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
	const uint8_t nop[2] = { CMD_GET_STATUS, SPI_NOP };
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
	case 125: return LORA_BW_125;
	case 250: return LORA_BW_250;
	case 500: return LORA_BW_500;
	default:  return -EINVAL;
	}
}

static uint8_t sx_ldro(void)
{
	uint32_t tsym_us = (LORA_TSYM_SCALE_US_KHZ << CONFIG_AKIRA_SX1262_SPREADING_FACTOR) /
			   CONFIG_AKIRA_SX1262_BANDWIDTH_KHZ;

	return tsym_us >= LORA_LDRO_TSYM_US;
}

static int sx_set_packet_params(uint8_t len)
{
	const uint8_t p[6] = {
		CONFIG_AKIRA_SX1262_PREAMBLE_LEN >> 8, CONFIG_AKIRA_SX1262_PREAMBLE_LEN & 0xFF,
		LORA_HEADER_EXPLICIT,
		len,
		LORA_CRC_ON,
		LORA_IQ_STANDARD,
	};

	return sx_cmd(CMD_SET_PACKET_PARAMS, p, sizeof(p));
}

/* Image calibration bands (§9.2.1, table 9-2), highest band first. */
static const struct {
	uint32_t min_hz;
	uint8_t freq[2];
} sx_image_cal[] = {
	{ 902000000U, { 0xE1, 0xE9 } },
	{ 863000000U, { 0xD7, 0xDB } },
	{ 779000000U, { 0xC1, 0xC5 } },
	{ 470000000U, { 0x75, 0x81 } },
	{ 0U,         { 0x6B, 0x6F } },
};

static int sx_calibrate_image(uint32_t f)
{
	size_t i = 0;

	while (f < sx_image_cal[i].min_hz) {
		i++;
	}
	return sx_cmd(CMD_CALIBRATE_IMAGE, sx_image_cal[i].freq, sizeof(sx_image_cal[i].freq));
}

static int sx_apply_frequency(uint32_t f)
{
	uint32_t rf = (uint32_t)(((uint64_t)f << SX1262_FREQ_STEP_SHIFT) / SX1262_XTAL_HZ);
	uint8_t b[4];

	sys_put_be32(rf, b);
	int ret = sx_calibrate_image(f);

	return ret ? ret : sx_cmd(CMD_SET_RF_FREQUENCY, b, sizeof(b));
}

static int sx_apply_power(int8_t dbm)
{
	/* PA is set for +22 dBm; SetTxParams scales down. */
	const uint8_t b[2] = { (uint8_t)CLAMP(dbm, TX_POWER_MIN_DBM, TX_POWER_MAX_DBM),
			       TX_RAMP_200US };

	return sx_cmd(CMD_SET_TX_PARAMS, b, sizeof(b));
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
		ret = sx_cmd(CMD_SET_RX, t, sizeof(t));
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

	k_msleep(SX1262_RESET_PULSE_MS);
	gpio_pin_set_dt(&sx_reset, 0);
	k_msleep(SX1262_RESET_WAIT_MS);
	sx.sleeping = false;
	sx.rx_armed = false;

	ret = sx_standby(STDBY_RC);
	if (ret) {
		return ret;
	}

#if DT_NODE_HAS_PROP(SX_NODE, dio3_tcxo_voltage)
	{
		uint32_t d = DT_PROP_OR(SX_NODE, tcxo_power_startup_delay_ms,
					SX1262_TCXO_DELAY_MS_DEF) * SX1262_STEPS_PER_MS;
		const uint8_t b[4] = { DT_PROP(SX_NODE, dio3_tcxo_voltage), d >> 16, d >> 8, d };

		sx_cmd(CMD_SET_DIO3_TCXO, b, sizeof(b));
	}
#endif
	/* DC-DC needs the inductor of the reference design (Ebyte E22 has it). */
	const uint8_t reg = REGULATOR_DCDC;
	const uint8_t cal = CALIBRATE_ALL;
	const uint8_t no_errors[2] = { 0, 0 };
	const uint8_t base[2] = { BUFFER_BASE_ADDR, BUFFER_BASE_ADDR };
	const uint8_t lora = PACKET_TYPE_LORA;

	sx_cmd(CMD_SET_REGULATOR_MODE, &reg, sizeof(reg));
	/* The POR calibration fails on a TCXO clock: recalibrate now (§9.2.1). */
	sx_cmd(CMD_CALIBRATE, &cal, sizeof(cal));
	/* XOSC_START_ERR is expected at POR with a TCXO (§13.3.6): clear it. */
	sx_cmd(CMD_CLEAR_DEVICE_ERRORS, no_errors, sizeof(no_errors));

	if (DT_PROP(SX_NODE, dio2_tx_enable)) {
		const uint8_t on = DIO2_RF_SWITCH_ON;

		sx_cmd(CMD_SET_DIO2_RF_SWITCH, &on, sizeof(on));
	}
	sx_cmd(CMD_SET_PACKET_TYPE, &lora, sizeof(lora));
	ret = sx_apply_frequency(sx.freq_hz);
	if (ret) {
		return ret;
	}

	const uint8_t pa[4] = { PA_DUTY_CYCLE_22DBM, PA_HP_MAX_22DBM, PA_DEVICE_SX1262, PA_LUT };
	uint8_t v;

	sx_cmd(CMD_SET_PA_CONFIG, pa, sizeof(pa));
	sx_read_reg(REG_TX_CLAMP_CONFIG, &v);
	sx_write_reg(REG_TX_CLAMP_CONFIG, v | TX_CLAMP_MASK);
	sx_apply_power(sx.power_dbm);
	sx_cmd(CMD_SET_BUFFER_BASE, base, sizeof(base));

	const uint8_t mod[4] = { CONFIG_AKIRA_SX1262_SPREADING_FACTOR, (uint8_t)bw,
				 CONFIG_AKIRA_SX1262_CODING_RATE - LORA_CR_DENOM_OFFSET, sx_ldro() };

	sx_cmd(CMD_SET_MODULATION_PARAMS, mod, sizeof(mod));
	sx_read_reg(REG_TX_MODULATION, &v);
	sx_write_reg(REG_TX_MODULATION,
		     bw == LORA_BW_500 ? (v & ~TX_MOD_NOT_BW500) : (v | TX_MOD_NOT_BW500));
	if (DT_PROP(SX_NODE, rx_boosted)) {
		sx_write_reg(REG_RX_GAIN, RX_GAIN_BOOSTED);
	}

	/* IrqMask, DIO1 mask, DIO2 mask (none), DIO3 mask (none) */
	const uint8_t irq[8] = { IRQ_USED >> 8, IRQ_USED & 0xFF,
				 IRQ_USED >> 8, IRQ_USED & 0xFF, 0, 0, 0, 0 };

	sx_cmd(CMD_SET_DIO_IRQ_PARAMS, irq, sizeof(irq));
	gpio_pin_interrupt_configure_dt(&sx_dio1, GPIO_INT_EDGE_TO_ACTIVE);

	uint8_t err[2] = { 0 };

	ret = sx_get(CMD_GET_DEVICE_ERRORS, err, sizeof(err));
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
		ret = sx_cmd(CMD_SET_SLEEP, &cfg, sizeof(cfg));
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

	const uint8_t whdr[2] = { CMD_WRITE_BUFFER, BUFFER_BASE_ADDR };

	sx_set_packet_params(len);
	sx_xfer(whdr, sizeof(whdr), (uint8_t *)data, len, false);
	sx_get_and_clear_irq();
	k_sem_reset(&sx.irq_sem);
	sys_put_be24(SX1262_TX_TIMEOUT_MS * SX1262_STEPS_PER_MS, t);
	ret = sx_cmd(CMD_SET_TX, t, sizeof(t));
	if (ret == 0) {
		k_sem_take(&sx.irq_sem, K_MSEC(SX1262_TX_TIMEOUT_MS + SX1262_TX_WAIT_MARGIN_MS));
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

	ret = sx_get(CMD_GET_RX_BUFFER_STATUS, st, sizeof(st));
	if (ret) {
		return ret;
	}
	if (st[0] == 0 || st[0] > max_len) {
		LOG_WRN("RX length %u, buffer %u", st[0], (unsigned)max_len);
		return 0;
	}

	const uint8_t rhdr[3] = { CMD_READ_BUFFER, st[1], SPI_NOP };

	ret = sx_xfer(rhdr, sizeof(rhdr), buf, st[0], true);
	if (ret) {
		return ret;
	}
	if (sx_get(CMD_GET_PACKET_STATUS, ps, sizeof(ps)) == 0) {
		sx.last_rssi = -(int16_t)ps[0] / PKT_STATUS_RSSI_DIV;
		sx.last_snr = (int8_t)ps[1] / PKT_STATUS_SNR_DIV;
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
	int ret = sx_get(CMD_GET_RSSI_INST, &v, sizeof(v));

	*rssi = -(int16_t)v / PKT_STATUS_RSSI_DIV;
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
#define ANA_LNA_EN     BIT(0)
#define ANA_MIXER_EN   BIT(7)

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

	if (!ret) ret = sx_write_reg(REG_ANA_LNA, lna & ~ANA_LNA_EN);
	if (!ret) ret = sx_write_reg(REG_ANA_MIXER, mix & ~ANA_MIXER_EN);
	if (!ret) ret = sx_cmd(CMD_SET_RX, t, sizeof(t));

	const uint8_t hdr[4] = { CMD_READ_REGISTER, REG_RNG_BASE >> 8, REG_RNG_BASE & 0xFF,
				 SPI_NOP };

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
