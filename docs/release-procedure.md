# Release procedure: from source to a firmware update in the field

One end-to-end procedure for people **and AI agents**: change the firmware, build it, make the
`.ssw` image, test it on the bench, hand it to the RPi team and install it in a cabinet.
Everything runs offline on the build PC; no internet or cloud service is needed.

Background: bootloader and image format `docs/phase5b-bootloader.md`; release folder
`releases/README.md`; RPi side `docs/remote-link-protocol.md` sections 14 and 15.

## 1. Files

| File | Made by | Used for | Who gets it |
|---|---|---|---|
| `releases/X.Y.Z/smartswitch-X.Y.Z.ssw` | `tools/make_release.py` | **FOTA** over the network: web Firmware tab or `tools/rpi_fota.py` on the RPi. 512-byte header (magic `SSWF`, version, size, SHA-256, CRC-32) + application | RPi team, for every update |
| `releases/X.Y.Z/smartswitch-X.Y.Z-app.hex` | same | ST-LINK, application at 0x08008000 (factory / tester) | production only |
| `releases/X.Y.Z/bootloader-A.B.C.hex` | same | ST-LINK, bootloader at 0x08000000, once per new or fully erased board | production only |
| `releases/X.Y.Z/RELEASE.txt` | same | version, build time, git commit, SHA-256 of each file, notes | keep with the files |
| `F407_smartswitch/Debug/F407_smartswitch.elf` | the build | input to the tools above, debugging | nobody |

**Secrets:** every image contains the web password (from `Core/Inc/web_secrets.h`) in plain
text. `releases/` is git-ignored (only its README is tracked). Never commit, publish or upload an
image to a public place; send `.ssw` files only over an encrypted channel (VPN, scp, encrypted
storage). Never print the password in a log, chat, document or commit.

## 2. Build PC requirements

- STM32CubeIDE 1.16.0 at `C:\ST\STM32CubeIDE_1.16.0` (toolchain GNU Tools for STM32 13.3 and
  `make` come with it; `make_ssw.py` looks for `arm-none-eabi-objcopy` there, otherwise on PATH).
- Python 3 (standard library only).
- `F407_smartswitch/Core/Inc/web_secrets.h` (untracked, holds the web password). Without it the
  build fails. On a new build PC copy it over a safe channel; never add it to git.
- Bench board with the bootloader, reachable on the LAN (lot board: 192.168.0.223).

## 3. Steps

Paths are relative to the repository root `Firmware/AC_switcherAndMonitor`.

1. **Branch.** Work on a feature branch; merge to `main` only after the bench tests pass
   (owner's decision).
2. **Version.** Bump `F407_smartswitch/Core/Inc/fw_version.h` (`FW_VERSION_MAJOR/MINOR/PATCH`; since 0.12.4 the
   string `FW_VERSION_STR` is made from them, check `/api/status` `fw.version` after the install) for
   every image that leaves the build PC. Two different builds must never share a version: the RPi
   script checks it with `--expect`.
3. **Web page** (only if `F407_smartswitch/web/` changed): `python tools/make_res.py`
   (regenerates `res.c`; never edit `res.c` by hand).
4. **Build** `F407_smartswitch`, configuration **Debug** (`make_release.py` reads
   `F407_smartswitch/Debug/F407_smartswitch.elf`):
   - CubeIDE: select the project, Debug, Build (hammer). No errors.
   - Or command line (Git Bash):
     ```bash
     P=/c/ST/STM32CubeIDE_1.16.0/STM32CubeIDE/plugins
     export PATH="$P/com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.13.3.rel1.win32_1.0.0.202411081344/tools/bin:$P/com.st.stm32cube.ide.mcu.externaltools.make.win32_2.2.0.202409170845/tools/bin:$PATH"
     cd F407_smartswitch/Debug && make -j8 all
     ```
   - Check RAM / CCM use in the build output: RAM and CCM are nearly full (0.12.3: ~480 B RAM and
     ~680 B CCM free).
   - Bootloader: rebuild `Bootloader` (**Release**) only if its sources changed; it is rarely updated.
5. **Image.** `python tools/make_release.py --notes "what changed"` writes `releases/X.Y.Z/`
   (all four files of section 1). It refuses to overwrite an existing version folder.
   For a quick test image without archiving: `python tools/make_ssw.py` → `build/smartswitch-X.Y.Z.ssw`.
6. **Bench test** (section 4). Fix, bump the version and repeat if anything fails.
7. **Commit** the source changes (never `web_secrets.h`, never `releases/*`), merge to `main`
   when the owner agrees, push.
8. **Hand over** to the RPi team: `smartswitch-X.Y.Z.ssw` + the version number + short notes
   (which RPi-visible fields or events changed; update `docs/remote-link-protocol.md` section 14).
9. **Field install** by the RPi team (section 5): one cabinet first, then the rest.

## 4. Bench test before every release

Minimum for every image:

- Install on the bench board by FOTA, the same path the field uses:
  `python tools/rpi_fota.py releases/X.Y.Z/smartswitch-X.Y.Z.ssw --ip 192.168.0.223 --password-file <file> --expect X.Y.Z`
  (password file outside the repo, deleted afterwards) or web → Firmware tab. Result must be
  `COMMITTED` (exit 0).
- `GET /api/status`: `fw.version` new, `storage.state` READY, `storage.write_errors` 0,
  `sys.safe_mode` false, `acq.restarts` 0, `surge.store` READY, heap_min not lower than before
  (0.12.3: 5096 B).
- The remote link reconnects (`remote.state`) if an RPi or simulator is running.

Bigger changes (storage layout, acquisition, surge, control, network, bootloader):

- Production tester full run (`F:\SmartSwitch\Production\tester`, `--release X.Y.Z`). It flashes
  by ST-LINK: fit the DIS_WDT jumper first. The relay test energizes coils: only with the
  owner's OK at that moment.
- 24 h soak with the ST-LINK cable removed **at the board** (an ST-LINK on NRST resets the board
  when its USB loses power) and the **DIS_WDT jumper removed** (as in the field). Pass: no BOOT
  event in the event log (`sys.reset_count` alone is not enough: it is cleared after 10 min),
  `sys.watchdog.phase` = `run` in every poll, no `stopped kicking` line in the serial log (do not
  filter out lines containing "heartbeat"), heap_min flat, write errors 0.
- Storage layout changes: test the upgrade from the previous field version, a power cut during
  migration, and remember that older firmware cannot read a newer layout (no downgrade).

## 5. Installing in the field

- Through the cabinet RPi: `tools/rpi_fota.py`, guide in `docs/remote-link-protocol.md`
  section 15 (Thai). About 1.5 min per board; relays keep their state; ~30 s without
  measurement or relay commands while the bootloader installs.
- On site with a laptop: web page → Firmware tab → Upload → Install and reboot (password).
- Automatic safety: a new image that does not confirm itself within 3 boots is rolled back by
  the bootloader (`ROLLED_BACK`). Manual: Firmware tab → Roll back (restores the previous image).
- **Do not install anything older than 0.12.2** on a board that runs 0.12.2 or later (flash
  layout 2: older firmware sees the storage as foreign data). Use `--expect`.

## 6. Rules for AI agents doing this work

- Read `AGENTS.md` first; check `git status` before editing.
- Never print, log or commit the web password, the remote-link key, `web_secrets.h` or any
  `releases/` image.
- Never send a relay OFF / power-cycle / `SET` command or run the tester relay test without the
  owner's explicit OK at that moment. A FOTA install reboots the board but does not touch the
  relays.
- Close any serial logger before sending serial commands (COM3 opens only once).
- Ask the owner before merging, pushing or handing an image to the RPi team.
- Record what was tested and the result in the phase document of the change.
