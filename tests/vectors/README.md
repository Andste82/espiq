<!-- SPDX-License-Identifier: CC0-1.0 -->
# Protocol test vectors

Reference frames for the ESPIQ protocol ([`PROTOCOL.md`](../../docs/PROTOCOL.md) 12), for tests of any implementation.

All files are plain text with one vector per line and spaces between the columns. Bytes are hex, `-` means none.

| File | Columns | Contents |
|---|---|---|
| `crc.txt` | name, bytes, CRC-8, CRC-32 | check values (3.1); the CRCs are hex numbers |
| `frames.txt` | name, frame | every kind and every command, with answers, errors, events and reports (3, 4, 8, 9, 10) |
| `payloads.txt` | name of a frame, fields | the fields of the events and reports in `frames.txt` |
| `items.txt` | name, item, fields | one item of every key (5, 6, 7.2, 10.1) |
| `receiver.txt` | name, input, accepted frames, discarded bytes, CRC errors | finding frames in damaged input (3.3) |
| `index.txt` | expected index, `aux`, index | the 64-bit sample index (7.3, 10.2), decimal |
| `sequence_rx.txt` | `host` or `device`, name, frame | discover and receive (11) |
| `sequence_tx.txt` | `host` or `device`, name, frame | discover and transmit (11) |

- A field is `name:type=value`, in the order of the bytes. `str` is a string without terminator, `u24` has three bytes.
- `receiver.txt`: the accepted frames are separated by commas. The receiver starts without having seen a frame, takes
  payloads of up to 4096 bytes and does not check the length of `DATA`. The input ends with a pause, as in 3.3 step 4.
- `index.txt`: an index below the expected one is an error in RX and a duplicate in TX.
- The sequences show an example device. Its values, and the order of items in its answers, are not required of others.
  In `sequence_rx.txt` it drops 16 samples on the way. The samples are a tone at 1/16 of the rate above the centre.

`python3 gen_vectors.py` writes all of them.

Everything in this folder is in the public domain under [CC0 1.0](LICENSE): use it in any project, under any license,
without naming the source. The rest of ESPIQ is under the GPL.
