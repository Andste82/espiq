/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * S31 §2.2: the RF-SRAM belongs to the dump/playback engine while it runs, so the heap must never use it. The area
 * above S31_RF_SRAM_END holds data of the ROM; the SDK reserves it.
 */
#include "chip_regs.h"
#include "esp_private/startup_internal.h"
#include "heap_memory_layout.h"

SOC_RESERVE_MEMORY_REGION(S31_RF_SRAM_START, S31_RF_SRAM_END, espiq_s31_rf_sram);

/* §2.3: the gate survives a restart, and while it is open the ROM has no access to its data. Before the heap starts. */
ESP_SYSTEM_INIT_FN(espiq_s31_close_gate, CORE, BIT(0), 2)
{
    reg_write(S31_GATE_REG, 0);
    return ESP_OK;
}
