# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# The chip selects the transport (chip_pre.cmake). uart, usb+usj: only what does not depend on the chip, the
# drivers lie in chips/<chip>. It comes as a build property, because this file also runs in a script
# of its own to find the requirements, and only build properties reach that.
idf_build_get_property(transport ESPIQ_TRANSPORT)
if(transport STREQUAL "usj+uart")
  set(srcs "src/two_links.c" "src/usj_driver.c" "src/uhci_driver.c" "src/uart_link.c")
  set(requires esp_driver_usb_serial_jtag esp_hal_systimer esp_driver_dma esp_hal_dma esp_hal_uart esp_rom log)
elseif(transport STREQUAL "uart")
  set(srcs "src/uart_link.c")
elseif(transport STREQUAL "usb+usj")
  set(srcs "src/two_links.c")
  set(driver_includes "src")      # the drivers use frame_out.h and links.h
else()
  message(FATAL_ERROR "ESPIQ_TRANSPORT is '${transport}', known are usj+uart, uart and usb+usj")
endif()
idf_component_register(SRCS ${srcs} "src/frame_out.c" "src/frame_in.c" INCLUDE_DIRS "include" ${driver_includes}
                       REQUIRES espiq_core bloc
                       PRIV_REQUIRES espiq_platform ${requires} esp_hw_support hal soc freertos)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
