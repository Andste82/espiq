# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# ESP32-S31, included before project() (PLAN.md 5). Pins the IDF revision and adds the chip's components.
set(ESPIQ_IDF_VERSION "6.1")   # private PHY declarations in phy_private.h are for this revision
set(ESPIQ_TRANSPORT "usj")     # until the driver for USB High-Speed exists (PLAN.md 10.1, step 2)
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}")
