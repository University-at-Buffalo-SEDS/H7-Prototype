# Flash protection (proposal)

**Status: proposal. Nothing in this repository changes option bytes.**
`./build.py protect` only prints a plan (a dry run). It never connects to a
board, and `--apply` is refused.

Today, no option byte on the board is set. Readout protection (RDP) is at
level 0, sector 0 (the bootloader) has no write protection, and the brown-out
reset level is whatever the factory set. Read the real values on the first
board (step 0 of [bringup.md](bringup.md)) before deciding anything below.

Register facts come from RM0468 (STM32H72x/73x) and the CMSIS header. Check
anything marked *verify* against RM0468 and the board itself before applying.

## What protection is for

| Risk | Option byte that addresses it |
|---|---|
| A firmware bug or a wrong tool invocation erases or overwrites the bootloader in sector 0 | WRP (write protection) on sector 0 |
| Someone with an ST-Link reads the vehicle's SEDSnet E2E key from the provisioning record (sector 6). The bootloader holds only the team's Ed25519 *public* key, which is not secret ([flight-keys.md](flight-keys.md)) | RDP level 1 or 2 (an RDP 1 → 0 regression mass-erases internal flash, provisioning record included) |
| A sagging supply corrupts a flash write or executes garbage. The HyperFlash S26HL512T and the HyperRAM IS66WVH64M8DBLL are 3 V parts (2.7 V minimum) | BOR level |

### What RDP does not protect

RDP covers internal flash only. The application executes from the external
HyperFlash, which anyone can read directly. Assume a debugger can also read it
through the memory-mapped OCTOSPI window, even at RDP 1 (*verify*). Since
LaunchCore 3.0 a flight image carries no key: the SEDSnet E2E key is in the
provisioning record in internal flash (sector 6), which RDP does cover. A
non-flight image still carries the development E2E key as a fallback; that key
is public anyway (it is in the repository). Once the application has loaded
the key it lives in RAM, so a debugger attached at RDP 0 can still read it.

## Option bytes on the STM32H735

All of these registers are readable over SWD at RDP 0 and 1. Read them in one
command:

```sh
STM32_Programmer_CLI -c port=SWD mode=UR -r32 0x5200201C 0x28
```

Decode the output with `./build.py protect --decode OPTSR=0x... WPSN=0x...`.

| Register | Field | Meaning | Proposal |
|---|---|---|---|
| `FLASH_OPTSR_CUR` 0x5200201C | `RDP[15:8]` | 0xAA = level 0; 0xCC = level 2; anything else = level 1 (0xBB by convention) | Level 1 on flight boards, after bring-up (D2). Level 2 only by Rylan's decision (D3). |
| | `BOR_LEV[3:2]` | 0 = off (POR/PDR only, about 1.62 V); 1 ≈ 2.1 V; 2 ≈ 2.4 V; 3 ≈ 2.7 V | 3, after measuring the 3V3 rail (D4) |
| | `IWDG1_SW[4]` | 1 = IWDG1 is started by software (the application does this, 4 s timeout); 0 = it runs from reset | Keep 1. With 0, the bootloader would have to feed IWDG1 during the whole recovery wait. |
| | `SECURITY[21]` | Secure access mode (root secure services) | Keep clear. It changes the boot flow and is hard to undo. |
| | `NRST_STOP/STBY_D1`, `FZ_IWDG_*`, `IO_HSLV`, `ST_RAM_SIZE` | Low-power reset behaviour, watchdog freeze in low power, I/O speed, ST RAM size | Keep the factory values |
| `FLASH_WPSN_CUR1` 0x52002038 | `WRPSN[7:0]` | Bit n = 0 write-protects sector n | Clear bit 0 only, so sector 0 holds the bootloader and nothing else is protected (D1). Sectors 1–5 (metadata, persistent store, bootloader staging) must stay writable. |
| `FLASH_PRAR_CUR1` 0x52002028 | PCROP area, `DMEP[31]` | Execute-only area; with DMEP=1 it is erased on RDP regression | Keep disabled. The provisioning record is *data* that the bootloader and the application read, so it cannot live in an execute-only area. |
| `FLASH_SCAR_CUR1` 0x52002030 | Secure area, `DMES[31]` | Secure-user area used with SECURITY | Keep disabled |
| `FLASH_BOOT_CUR` 0x52002040 | `BOOT_ADD0/1` | Boot addresses for BOOT0 = 0 and BOOT0 = 1 | Keep the defaults (0x0800, 0x1FF0) |

### Sector 0 write protection and bootloader self-update

WRP on sector 0 and over-the-air bootloader updates are mutually exclusive.
LaunchCore's self-update erases sector 0 from RAM. If WRP refuses the erase,
the old bootloader comes back up and **retries the staged update on every
boot** until the bundle is cleared (LaunchCore `docs/stm32h7_hyperbus.md`).

The proposal is to accept that trade-off. A flight board gets bootloader
updates on the bench only, in this order:

1. Remove WRP over SWD.
2. Run the update (bring-up step g, with SWD attached).
3. Reapply WRP.

A small firmware change would make this safe: the application could refuse
an OTA bundle (`kind 1`) with BAD_STATE while `FLASH_WPSN_CUR1` bit 0 is clear,
instead of staging a bundle that cannot be applied (D6). That change is not
implemented. It only matters once WRP is in use.

## RDP levels

| Level | What it blocks | Can you go back? | What going back costs |
|---|---|---|---|
| 0 | Nothing | n/a | n/a |
| 1 | Debugger, RAM boot and system-bootloader access to internal flash. Firmware runs normally, so LCRP recovery and OTA still work. SWD still connects, and peripheral registers (including the option registers) stay readable. | Yes: set RDP back to 0xAA | **A mass erase of all internal flash**: the bootloader, both metadata copies, the persistent store (calibration and settings) and the staging sector. Option bytes are kept. PCROP and secure areas are erased only with DMEP/DMES = 1. |
| 2 | Everything that level 1 blocks, plus **permanently**: SWD/JTAG are disabled, booting from RAM or the system bootloader is disabled, and option bytes are frozen. WRP, BOR and RDP can never change again. | **No. Irreversible.** | n/a |

Level 2 decides the board's whole future: from then on, the only way to change
its firmware is the bootloader's own update paths. A bad bootloader update, or
a bootloader bug that breaks LCRP and OTA, means replacing the MCU. Combined
with WRP on sector 0, the bootloader can never be changed again, not even to
fix a bug. **Level 2 requires Rylan's explicit decision (D3).** This proposal
does not recommend it now.

## How build.py would apply them

The proposal is a separate, explicit command, never a side effect of `build`,
`flash` or `ota`. Today `./build.py protect` implements only the dry run.

```sh
./build.py protect --profile wrp  --bor-level 3            # sector 0 WRP (+ BOR)
./build.py protect --profile rdp1 --bor-level 3 --board h7-001
./build.py protect --profile rdp2 --board h7-001            # prints the plan; Rylan's decision
./build.py protect --decode OPTSR=0x1BC6AAF0 --decode WPSN=0xFF   # decode a read-back
```

The plan, from `tools/option_bytes.py` (unit tested in `tests/test_option_bytes.py`):

1. **Identify.** `STM32_Programmer_CLI -c port=SWD mode=UR` must report device
   ID 0x483. A future apply step would also record the 96-bit UID.
2. **Read.** Run `-ob displ`, which shows the field names this CLI version
   uses, and read the registers with `-r32 0x5200201C 0x28`.
3. **Preflight.** Refuse unless RDP is 0, SECURITY is clear and no PCROP or
   secure area is set.
4. **Back up** the persistent store, for `rdp1`/`rdp2` only:
   `-u 0x08060000 0x40000 <board>-persist.bin`. Once a board is at level 1,
   going back erases the store.
5. **Write WRP and BOR.** `-ob nWRP0=0 BOR_LEV=3`, after typing `yes`.
   `nWRP0` is the one field name not yet confirmed for this part: compare it
   with the `-ob displ` output from step 2 first. The plan prints that warning.
6. **Verify.** Re-read the registers. `option_bytes.verify()` then checks that
   the RDP level, BOR level and WRP sectors match the plan, and that
   OPT_BUSY, OPTCHANGEERR and SECURITY are all clear.
7. **Raise RDP.** For level 1: `-ob RDP=0xBB`, after typing `yes`. For level 2:
   `-ob RDP=0xCC`, only after typing exactly
   `PERMANENTLY LOCK <board>`. `yes` is not accepted, nor is the phrase in the
   wrong case or with the wrong board name.
8. **Power-cycle** the board, then re-read and verify again.

A future `--apply` would run these steps in order. It would stop at the first
failed check and write a log of the board, the UID and the registers before
and after. The log contains no key material.

## Recovery at each level

The ST-Link and STM32_Programmer_CLI are on the bench. "Factory flash" means
`./build.py flash`: the bootloader goes over SWD, then the app goes over LCRP
to slot A. The ST-Link cannot program the HyperFlash itself.

| State | Recovery |
|---|---|
| Level 0, no WRP | Factory flash. A bricked bootloader, for example after a self-update was interrupted by a power loss: `STM32_Programmer_CLI -c port=SWD mode=UR -e all`, then `./build.py flash`. Restore calibration with `-w <board>-persist.bin 0x08060000` if you have a backup. |
| Level 0, WRP on sector 0 | Remove WRP: `-ob nWRP0=1` (*verify the field name*). Then recover as at level 0. If a staged bundle is stuck retrying, removing WRP and resetting lets it apply. |
| Level 1 | The application can still be reinstalled without SWD: `./build.py flash --stage app` (LCRP) or OTA, because the bootloader is intact. To reflash the bootloader: (1) remove WRP first. At level 1 you can still change option bytes, and it is not certain the regression erase overrides WRP (*verify*), so the safe order is WRP first. (2) Set `-ob RDP=0xAA`, which mass-erases internal flash. (3) Power-cycle. (4) Factory flash. (5) Restore the persistent-store backup. (6) Reapply the protection. HyperFlash is not erased, but the metadata is gone, so the bootloader enters recovery and LCRP installs slot A again. |
| Level 2 | No SWD, no option-byte changes, no regression. Only the bootloader's LCRP recovery and the application's OTA remain. If the bootloader itself is broken, **the board cannot be recovered** without replacing the MCU. |

## Decisions for Rylan

- **D1.** Should flight boards have WRP on sector 0? Proposed: yes, which makes
  bootloader updates bench-only (SWD attached, WRP removed and reapplied).
- **D2.** Should flight boards be at RDP level 1? Proposed: yes, after
  bring-up and the bootloader self-update test. The cost is that bench
  reflashing the bootloader needs a mass erase and a calibration restore.
- **D3.** RDP level 2? **Not proposed.** It is irreversible: SWD is gone for
  good, option bytes are frozen, and a bad bootloader means a dead board. Only
  by Rylan's explicit decision, per board.
- **D4.** Which BOR level? Proposed: 3 (about 2.7 V), the memories' minimum
  supply. Measure the 3V3 rail's worst-case droop on the first board first,
  under USB-only power and under load transients.
- **D5.** Resolved by LaunchCore 3.0: flight images carry no E2E key; each
  vehicle's key is provisioned into sector 6, which RDP protects.
- **D6.** Should the firmware refuse bootloader-bundle OTA while sector 0 is
  write-protected? Proposed: yes, together with D1.

## Future work (not proposed now)

- **OTFDEC.** The H735 can decrypt OCTOSPI reads on the fly. The bootloader,
  itself protected by RDP, would load the OTFDEC keys, and the application
  image in HyperFlash would be stored encrypted. That protects the application
  and the E2E key at rest.
- Done in LaunchCore 3.0: each vehicle's E2E key is provisioned into internal
  flash (sector 6) at flash time instead of compiled into the shared image,
  and images, bundles and provisioning records carry Ed25519 signatures, so a
  board read out at level 0 reveals no key that can sign for other boards
  ([flight-keys.md](flight-keys.md), LaunchCore `docs/security_model.md`).
