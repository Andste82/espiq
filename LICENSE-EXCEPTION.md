# Additional permission under GNU GPL version 3 section 7

ESPIQ is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later
version (see `LICENSE`).

Copyright (C) 2026 Andste82

**Additional permission (Espressif binary libraries).** If you modify this program, or any covered work, by linking
or combining it with the binary-only libraries that Espressif Systems distributes with ESP-IDF (for example
`libphy.a`, `librftest.a`, `libbtbb.a`, `libpp.a`, `libnet80211.a`, `libcoexist.a`, `libble_app.a` and the chip ROM),
or a modified version of those libraries, containing parts covered by the terms of their respective licences, the
licensors of this program grant you additional permission to convey the resulting work. Corresponding Source for a
non-source form of such a combination shall include the source code for the parts of this program used, as well as
that of the covered work, but need not include the source code of those Espressif libraries, which is not available.

This permission applies only to the code whose copyright holders have granted it. Code added by others under plain
GPL-3.0 is not covered unless they grant the same permission.

## Parts under other licences

| Part | Licence | Note |
|---|---|---|
| BLOC (`https://github.com/Andste82/bloc`), when included | MIT | keeps its own licence notice; MIT is compatible with GPL-3.0 |
| Protocol test vectors, `tests/vectors/` | CC0-1.0 | own work, free for every implementation |
| ESP-IDF (Espressif) | Apache-2.0 | compatible with GPL-3.0 |
| esptool-js (Espressif), on the page for flashing | Apache-2.0 | downloaded when the page is built, not in the repository |
| Espressif PHY/RF binary libraries | Apache-2.0, object form only | covered by the additional permission above |

Facts (register addresses, bit fields, call sequences, measured values) were taken from the GPL-3.0 projects
`ESPARGOS/esp-sdr`, `whstudio123/esp32-iq-tx` and `cyber-murmel/zsdr`; no code was copied.

This is a project decision, not legal advice.
