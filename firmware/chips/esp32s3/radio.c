/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S3 radio: bring-up without the Wi-Fi stack, tuning, gain, analog filter, the path of the transmitter.
 * Sequences and facts: docs/HARDWARE-ACCESS-ESP32S3.md §2.2 (bring-up), §6 (tuning), §7 (gain, filter), §10 (TX).
 */
#include "s3.h"

#include "chip_regs.h"
#include "esp_phy_init.h"
#include "esp_private/wifi.h"
#include "esp_private/periph_ctrl.h"
#include "esp_rom_sys.h"
#include "nvs_flash.h"
#include "phy_private.h"
#include "soc/periph_defs.h"

#define DEFAULT_HZ       2450000000ull
#define CORR_LIMIT_PPB   100000
#define DIVIDER_BELOW_HZ 2210000000ll  /* the PLL itself begins at 2206 MHz (§6.1) */
#define SETTLE_US        3000u
#define TX_SETTLE_US     50u
#define GAIN_STEP_CDB    100
#define GAIN_INDEX_MAX   82
#define GAIN_US          5u

/* librftest.a references this application symbol; ESPIQ has no RF-test console. */
int cmd_parse(void);
int cmd_parse(void) { return -1; }

static uint8_t filter_code = S3_FILTER_STREAM;
static int gain_index = 60;

static void divider(bool on)
{
    const uint8_t v = rom_chip_i2c_readReg(S3_ANA_DIVIDER, S3_ANA_HOST, S3_ANA_DIVIDER_REG);
    rom_chip_i2c_writeReg(S3_ANA_DIVIDER, S3_ANA_HOST, S3_ANA_DIVIDER_REG,
                          on ? v | S3_ANA_DIVIDER_ON : v & ~S3_ANA_DIVIDER_ON);
}

/* The analog stages only follow an index that changes: after a channel setup they can be 20 dB lower, and the same
 * index again leaves them there (§7.1). So the way goes over the one beside it. */
static void apply_gain(void)
{
    force_rx_gain(1, gain_index ? gain_index - 1 : 1, 0);
    esp_rom_delay_us(GAIN_US);
    force_rx_gain(1, gain_index, 0);
}

static void apply_filter(void)
{
    for (uint32_t reg = S3_ANA_FILTER_I; reg <= S3_ANA_FILTER_Q; reg++) {
        const uint8_t old = rom_chip_i2c_readReg(S3_ANA_FILTER, S3_ANA_HOST, reg);
        rom_chip_i2c_writeReg(S3_ANA_FILTER, S3_ANA_HOST, reg, (old & ~S3_ANA_FILTER_MASK) | filter_code);
    }
}

/* What the PLL has to be set to for hz. corr_ppb is what has to be added to every frequency, because the reference is
 * off by the opposite. The PLL cuts its divider off, it does not round (§6.2), so what it reaches can be told. */
typedef struct { uint32_t mhz; int32_t khz; bool divided; uint64_t actual_hz; } lo_t;

static bool lo_for(uint64_t hz, int32_t corr_ppb, lo_t *lo)
{
    if (corr_ppb < -CORR_LIMIT_PPB || corr_ppb > CORR_LIMIT_PPB) return false;
    const int64_t scale = 1000000000ll + corr_ppb;
    int64_t pll = ((int64_t)hz * scale + 500000000ll) / 1000000000ll;
    lo->divided = pll < DIVIDER_BELOW_HZ;
    if (lo->divided) pll = pll * 6 / 5;
    const int64_t khz = (pll + 500) / 1000;
    lo->mhz = (uint32_t)((khz + 500) / 1000);
    lo->khz = (int32_t)(khz - (int64_t)lo->mhz * 1000);
    const int64_t word = khz * 65536 / 30000;
    int64_t reached = (word * 30000000 + 32768) / 65536;
    if (lo->divided) reached = reached * 5 / 6;
    lo->actual_hz = (uint64_t)((reached * 1000000000ll + scale / 2) / scale);
    return true;
}

/* set_chanfreq() expects the divider off; it is switched on behind the path. */
static void set_lo(const lo_t *lo)
{
    divider(false);
    set_chanfreq(2412, 0);
    set_rf_freq_offset(0, lo->mhz, lo->khz);
}

static bool locked(void)
{
    return !(rom_chip_i2c_readReg(S3_ANA_PLL, S3_ANA_HOST, S3_ANA_PLL_WINDOW) >> 2 & 3u);
}

/* rom_pbus_xpd_tx_off() only works in debug mode (§2.2). */
static void receive_path_on(void)
{
    stop_tx_tone(1);
    force_txon_mode(0, 0, 0);
    rom_pbus_debugmode();
    rom_pbus_xpd_tx_off();
    rom_set_txclk_en(0);
    rom_pbus_xpd_rx_on(1);
    rom_set_rxclk_en(1);
    rom_pbus_workmode();
}

espiq_err_t s3_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)sid;
    lo_t lo;
    if (!lo_for(hz, corr_ppb, &lo)) return ESPIQ_ERR_RANGE;
    set_lo(&lo);
    receive_path_on();
    if (lo.divided) divider(true);
    apply_filter();                    /* a channel setup writes the values of the PHY */
    apply_gain();
    esp_rom_delay_us(SETTLE_US);
    *actual_hz = lo.actual_hz;
    return locked() ? ESPIQ_OK : ESPIQ_ERR_RANGE;
}

espiq_err_t s3_init(void)
{
    esp_err_t e = nvs_flash_init();    /* the PHY keeps its calibration data in NVS */
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return ESPIQ_ERR_HW;
    if (!s3_core1_init()) return ESPIQ_ERR_NO_RESOURCE;
    reg_write(S3_DUMP_CTRL_REG, 0);
    reg_write(S3_PLAY_REG, 0);
    reg_write(S3_OWNER_REG, reg_read(S3_OWNER_REG) & ~S3_OWNER_MASK);
    esp_wifi_power_domain_on();
    periph_module_enable(PERIPH_WIFI_MODULE);
    esp_phy_enable(PHY_MODEM_WIFI);
    phy_wifi_enable_set(1);
    reg_write(S3_LANES_REG, S3_LANES_IQ);
    uint64_t hz;
    return s3_tune(ESPIQ_SID_RX, DEFAULT_HZ, 0, &hz);
}

/* §7.1. No AGC: it changes the gain in the middle of a signal. */
espiq_err_t s3_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb)
{
    (void)sid;
    if (automatic) return ESPIQ_ERR_NOT_SUPPORTED;
    const int32_t index = (cdb + GAIN_STEP_CDB / 2) / GAIN_STEP_CDB;
    if (index < 0 || index > GAIN_INDEX_MAX) return ESPIQ_ERR_RANGE;
    gain_index = index;
    apply_gain();
    *actual_cdb = index * GAIN_STEP_CDB;
    return ESPIQ_OK;
}

void s3_set_filter(uint8_t code)
{
    if (code == filter_code) return;
    filter_code = code;
    apply_filter();
    esp_rom_delay_us(SETTLE_US);
}

/* ---------- transmitter (§10.1, way A) ---------- */

/* §10.4: the PHY's own table, from the weakest step to the strongest */
static const struct { uint8_t gain; uint16_t bb, cdb; } steps[S3_TX_STEPS] = {
    {0, 0, 0}, {16, 0, 600}, {32, 0, 950}, {48, 0, 1225}, {49, 0, 1750}, {81, 0, 2125}, {82, 0, 2375}, {115, 0, 2950},
    {87, 0, 3300}, {119, 0, 3525}, {107, 0, 3700}, {95, 0, 3850}, {111, 0, 4000}, {127, 0, 4100}, {127, 0x80, 4300},
    {127, 0x100, 4500}, {127, 0x20, 4700}, {127, 0xa0, S3_TX_MOST_CDB}};
static uint32_t step;

espiq_err_t s3_transmitter_on(uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    lo_t lo;
    if (!lo_for(hz, corr_ppb, &lo)) return ESPIQ_ERR_RANGE;
    set_lo(&lo);
    rom_pbus_workmode();
    rom_pbus_xpd_rx_on(0);
    rom_pbus_xpd_tx_on(1, 0);
    step = 0;
    force_tx_gain(steps[0].gain, steps[0].bb, 0);
    if (lo.divided) divider(true);
    esp_rom_delay_us(SETTLE_US);
    if (!locked()) return ESPIQ_ERR_RANGE;
    force_txon_mode(1, 0, 0);
    esp_rom_delay_us(TX_SETTLE_US);
    *actual_hz = lo.actual_hz;
    return ESPIQ_OK;
}

/* A new step only takes effect when the transmitter switches on (§10.4): it is off for a few microseconds. */
int32_t s3_transmitter_level(int32_t cdb)
{
    uint32_t k = 0;
    while (k < S3_TX_STEPS - 1u && steps[k].cdb < cdb) k++;
    if (k != step) {
        step = k;
        force_txon_mode(0, 0, 0);
        force_tx_gain(steps[k].gain, steps[k].bb, 0);
        force_txon_mode(1, 0, 0);
    }
    return cdb - steps[k].cdb;
}

void s3_receiver_on(void) { receive_path_on(); }
