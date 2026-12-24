/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32 radio: bring-up without the Wi-Fi stack, tuning, receive gain, analog filter.
 * Sequences and facts: docs/HARDWARE-ACCESS-ESP32.md §2.2 (bring-up), §6 (tuning), §7 (gain, filter).
 */
#include "e32.h"

#include "chip_regs.h"
#include "esp_brownout.h"
#include "esp_phy_cert_test.h"
#include "esp_rom_sys.h"
#include "nvs_flash.h"
#include "phy_private.h"

#define DEFAULT_MHZ      2437u
#define CORR_LIMIT_PPB   100000
#define FILTER_SETTLE_US 200u
#define GAIN_SETTLE_US   20u
#define AGC_END_US       200u

volatile uint8_t e32_dc_mode = 2, e32_gain_changes;
static uint32_t gain_index = E32_GAIN_INDEX_MIN;
static bool receiving;                 /* the receive path is on and FORCE is set */
static uint8_t filter_code;            /* 0: not set yet */

/* librftest.a references this application symbol; ESPIQ has no RF-test console. */
int cmd_parse(void);
int cmd_parse(void) { return -1; }

/* A new index is taken while FORCE is on, the same one again is not (§7.1): so a neighbour comes first. */
static void apply_gain(void)
{
    const uint32_t near = gain_index > E32_GAIN_INDEX_MIN ? gain_index - 1u : gain_index + 1u;
    const uint32_t rest = (reg_read(E32_GAIN_REG) & ((1u << E32_GAIN_INDEX_SHIFT) - 1u)) | E32_GAIN_FORCE;
    reg_write(E32_GAIN_REG, rest | near << E32_GAIN_INDEX_SHIFT);
    esp_rom_delay_us(GAIN_SETTLE_US);
    reg_write(E32_GAIN_REG, rest | gain_index << E32_GAIN_INDEX_SHIFT);
}

bool e32_is_channel(const e32_lo_t *lo)
{
    return !lo->offset && ((lo->mhz >= 2412 && lo->mhz <= 2472 && (lo->mhz - 2412) % 5 == 0) || lo->mhz == 2484);
}

/* corr_ppb is what has to be added to every frequency, because the reference is off by the opposite. */
bool e32_lo(uint64_t hz, int32_t corr_ppb, e32_lo_t *lo)
{
    if (corr_ppb < -CORR_LIMIT_PPB || corr_ppb > CORR_LIMIT_PPB) return false;
    const int64_t scale = 1000000000ll + corr_ppb;
    const int64_t set = ((int64_t)hz * scale + 500000000ll) / 1000000000ll;
    lo->mhz = (uint32_t)((set + 500000) / 1000000);
    const int64_t rest = (set - (int64_t)lo->mhz * 1000000) * 1024;
    lo->offset = (int32_t)((rest + (rest < 0 ? -500000 : 500000)) / 1000000);
    const int64_t reached = (int64_t)lo->mhz * 1000000 + (int64_t)lo->offset * 15625 / 16;
    lo->actual_hz = (uint64_t)((reached * 1000000000ll + scale / 2) / scale);
    return true;
}

void e32_set_lo(const e32_lo_t *lo)
{
    const unsigned pll = ram_chip_i2c_readReg(E32_ANA_PLL, E32_ANA_HOST, 0);
    ram_chip_i2c_writeReg(E32_ANA_PLL, E32_ANA_HOST, 0, pll & ~E32_ANA_PLL_SEARCH);
    rom_set_rf_freq_offset(0, lo->mhz, lo->offset);
}

/* The bus of the radio blocks from the transmitter or the PHY start to receiving. rom_pbus_workmode() clears FORCE. */
static void receive_path_on(void)
{
    rom_pbus_workmode();
    rom_pbus_xpd_tx_off();
    rom_pbus_xpd_rx_on(1);
    rom_set_rxclk_en(1);
    reg_write(E32_FE_FORCE_REG, reg_read(E32_FE_FORCE_REG) | E32_FE_FORCE_RX);
    /* When FORCE rises, the AGC may be about to set a gain of its own, and then that one stays (0.1 to 0.5 % of all
     * cases). So the gain is set when the AGC is certainly quiet. */
    reg_write(E32_GAIN_REG, reg_read(E32_GAIN_REG) | E32_GAIN_FORCE);
    esp_rom_delay_us(AGC_END_US);
    apply_gain();
    receiving = true;
}

void e32_receiver_lost(void) { receiving = false; }

/* §6. Core 1 may capture meanwhile. The receive path stays on while tuning, and with it the gain. */
static void prepare_rx(const e32_lo_t *lo)
{
    const bool channel = e32_is_channel(lo);
    set_chanfreq(channel ? lo->mhz : 2412, 0);
    if (!channel) e32_set_lo(lo);
    if (!receiving) receive_path_on();
}

espiq_err_t e32_init(void)
{
    esp_err_t e = nvs_flash_init();    /* the PHY keeps its calibration data in NVS */
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return ESPIQ_ERR_HW;
    /* The IDF's own handler ends in a reset that leaves a carrier on (§10.6). */
    if (esp_brownout_register_callback(e32_reset) != ESP_OK) return ESPIQ_ERR_HW;
    e32_core1_init();
    /* The PHY library prints through the ROM, and UART0 carries the protocol. */
    esp_rom_install_channel_putc(1, NULL);
    esp_rom_install_channel_putc(2, NULL);
    esp_wifi_power_domain_on();        /* without it the PHY start hangs */
    esp_phy_rftest_config(1);
    esp_phy_rftest_init();
    e32_bank_mode(E32_BANKS_CPU);      /* the PHY leaves the lower bank to the engine */
    esp_phy_test_start_stop(0);
    prepare_rx(&(e32_lo_t){.mhz = DEFAULT_MHZ});
    e32_set_filter(E32_FILTER_STREAM);
    e32_guard();
    return ESPIQ_OK;
}

espiq_err_t e32_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)sid;
    e32_lo_t lo;
    if (!e32_lo(hz, corr_ppb, &lo)) return ESPIQ_ERR_RANGE;
    prepare_rx(&lo);
    *actual_hz = lo.actual_hz;
    return ESPIQ_OK;
}

espiq_err_t e32_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb)
{
    (void)sid;
    if (automatic) return ESPIQ_ERR_NOT_SUPPORTED;       /* the AGC jumps on a steady signal (§7.1) */
    const int32_t index = (cdb + E32_GAIN_STEP_CDB / 2) / E32_GAIN_STEP_CDB;
    if (index < E32_GAIN_INDEX_MIN || index > E32_GAIN_INDEX_MAX) return ESPIQ_ERR_RANGE;
    gain_index = (uint32_t)index;
    apply_gain();
    e32_gain_changes = e32_gain_changes + 1u;
    *actual_cdb = index * E32_GAIN_STEP_CDB;
    return ESPIQ_OK;
}

espiq_err_t e32_set_corrections(uint8_t sid, uint8_t dc_mode, uint8_t iq_mode)
{
    (void)iq_mode;                     /* one mode only */
    if (sid == 0) e32_dc_mode = dc_mode;
    return ESPIQ_OK;
}

void e32_set_filter(uint8_t code)
{
    if (code == filter_code) return;
    for (unsigned rail = 1; rail <= 2; rail++)
        ram_chip_i2c_writeReg(E32_ANA_FILTER, E32_ANA_HOST, rail, E32_ANA_FILTER_SET | code);
    filter_code = code;
    esp_rom_delay_us(FILTER_SETTLE_US);
}
