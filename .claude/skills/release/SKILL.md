---
name: release
description: Prepare and publish a release of ESPIQ, or write or correct the notes of one on GitHub. Use for "release", "new version", "tag", "release notes". Gives the steps and the fixed format of title and notes.
---

# Release of ESPIQ

All releases look the same. The model is always the newest release: `gh release view <tag> --json name,body`.

**Ask before** merging the version, before pushing the tag (it publishes), and before any change to a release that is
already out, unless the user has just asked for exactly that.

## 1. Prepare

1. `main` is up to date and its CI is green. Everything that belongs to the release is merged.
2. Collect the changes: `git log <last tag>..origin/main` and `git diff --stat <last tag> origin/main -- host`. The diff
   tells whether the host tools have changed.
3. Choose the version with the user. Ids, levels or formats that stop existing programs from working need a new minor
   version and the section "Changed: check your programs".
4. On a branch `release-X.Y.Z`:
   - `PROJECT_VER` in `firmware/CMakeLists.txt`
   - the esptool commands in the README, one line per chip, new chips included
5. Build the image of at least one connected board with the target `merge-bin`, write it as the README says, check the
   version with `espiq info` and receive once.
6. Commit "Version X.Y.Z", push, open a PR with the same title.
7. Write the notes now, before the tag, to a file outside the repository, and show them to the user.

## 2. Publish

1. CI of the PR is green: merge by rebase. Wait for CI on `main`.
2. `git tag vX.Y.Z && git push origin vX.Y.Z` on that commit. The tag is lightweight and equals `v` + `PROJECT_VER`.
3. CI builds all chips and creates the release, but with the tag as title and a list of PRs as notes. Replace both as
   soon as it exists. **The release is not finished before this step:**

   ```sh
   gh release edit vX.Y.Z --title "ESPIQ X.Y.Z" --notes-file notes.md
   ```

## 3. Check

- Title `ESPIQ X.Y.Z`; pre-release for 0.x; not a draft
- One `espiq-X.Y.Z-<chip>.bin` for each chip in the `matrix` of `.github/workflows/ci.yml`, and `SHA256SUMS`;
  `sha256sum -c SHA256SUMS` after a download
- The notes name the same files, and no old version is left in them except where the text compares
- https://andste82.github.io/espiq/firmware.json offers the version (the workflow "Web page" runs after CI)

## Format of the notes

English, plain words, for users and not for developers. No list of PRs, no "What's Changed", no "Full Changelog", no
names. Write each paragraph and each list item in **one line**: GitHub shows line breaks in release notes. Sections are
bold lines, not headings, in this order. Leave out a section marked "if any" when it would be empty.

````markdown
<Nth> pre-release of ESPIQ. New: <the one to four main points>.

**Firmware**

The easiest way is [andste82.github.io/espiq](https://andste82.github.io/espiq/): it flashes the board from Chrome or Edge. Or write the file with esptool:

| File | Chip | Connection |
|---|---|---|
| `espiq-X.Y.Z-esp32c5.bin` | ESP32-C5 | USB port of the chip, or UART |
<one row per chip, in the order of the table in the README>

```sh
pip install esptool
esptool --chip <chip> -p /dev/ttyACM0 write-flash 0x0 espiq-X.Y.Z-<chip>.bin
```

Both ways replace everything on the board. Flash the ESP32-S31 through its socket for USB-Serial/JTAG.

Build the host tools (`espiq`, `libespiq`, SoapySDR driver) from the source as described in the [README](https://github.com/Andste82/espiq/blob/vX.Y.Z/README.md#quick-start).

**New**                                   <if any>

- **<Chip or part>:** <what it can do now, with numbers>

**Fixed**                                 <if any>

- **<Chip or part>:** <what the user noticed, and that it is gone>

**Changed: check your programs**          <if any>

- <what behaves differently, and what to do>

<"The host tools are the same as in A.B.C, and the" or "The"> protocol is still <version>.

**Known limits**

- <flash and PSRAM each chip needs>
- <limits of single chips>
- <limits of all: UART, open issues with their number>
- Levels are relative, not calibrated in dBm.

You are responsible for what you transmit.
````

- Take the known limits from the last release and check each one: is it still true, is its issue still open? Add the new
  ones, above all what was not measured.
- Numbers come from `espiq caps` and the README, not from memory.
- Links to files of the repository contain the tag, not `main`.
