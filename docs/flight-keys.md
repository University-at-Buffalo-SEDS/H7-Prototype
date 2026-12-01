# Keys, signing and flight builds

The H7 uses LaunchCore 3.0's security model (LaunchCore `docs/security_model.md`,
`docs/key_management.md`, `docs/provisioning.md`). There are three kinds of
key material:

| What | Where | Secret? |
|---|---|---|
| Team signing key: Ed25519, signs images, bootloader bundles and provisioning records | `keys/seds-signing.lckey` in LaunchCore (the same file in every board repository), **encrypted** with Argon2id + ChaCha20-Poly1305 | The file is committed; the **passphrase** is the secret (team password manager, sealed backup) |
| Team public key | `keys/seds-signing.pub` in LaunchCore, built into every signing bootloader | No |
| A vehicle's SEDSnet E2E key (key id `0x48370001`) | A named secret inside the `.lckey`, for example `e2e-h7-prototype`. The flash tool sends it to the board in a signed **provisioning record**, which the bootloader stores in internal flash sector 6 (`0x080C0000`) | Yes |

`config/dev_e2e.key` is the development E2E key. It is public (it's in the
repository). Non-flight builds with `--encryption` compile it in, but only as
a fallback for a board that has no provisioned key. Flight builds don't
contain it at all. The old HMAC bootloader key (`config/dev_bootloader_signing.key`)
is gone: LaunchCore 3.0 removed HMAC signatures.

## Build modes

| | Debug (`./build.py build`) | Release (`--release`) | Flight (`--flight`) |
|---|---|---|---|
| Bootloader | **no-sign bench bootloader**: checks no signatures, runs signed and unsigned images | signing bootloader, trusts the team public key | signing bootloader, trusts the team public key |
| Slot images, bundle | unsigned (labelled NO-SIGN) | signed with the team key | signed with the team key |
| Passphrase needed | no | once per build (unless stored, below) | once per build (unless stored) |
| E2E key (with `--encryption`) | provisioned key, else the dev key | provisioned key, else the dev key | **provisioned key only**; without one, SEDSnet stays off |
| Override | `--sign` | `--no-sign` | always signed |

A signing bootloader refuses unsigned images, bundles and provisioning
records, on every path (recovery, OTA, boot). A board with a Debug bootloader
runs everything, so Release and flight images can be tested on it. To move a
board to signing, flash the bootloader stage of a Release or flight build:
`./build.py flash --release`.

With signing on, LaunchCore's verify-at-boot also checks the whole slot
(CRC-32 on the CRC unit, SHA-256 on the HASH peripheral, then the Ed25519
signature) on every boot. If a confirmed slot fails the check, the bootloader
marks it bad and boots the other one.

## The passphrase

A signed build asks for the passphrase once, at the end of the build
(`tools/sign_release.py` signs both slot images and the bundle with one
unlock). An unchanged rebuild does not sign again and doesn't ask. To avoid
the prompt on your own machine, store the passphrase in the OS password store
(macOS Keychain, Windows Credential Manager, Linux Secret Service):

```sh
.venv/bin/python build/Release/_deps/sedslaunchcore-src/tools/launchcore_keys.py remember \
    --key-file build/Release/_deps/sedslaunchcore-src/keys/seds-signing.lckey
```

`forget` removes it. For unattended builds, LaunchCore also reads
`LAUNCHCORE_KEY_PASSPHRASE_FD` or `LAUNCHCORE_KEY_PASSPHRASE_FILE` (mode 600).
Avoid `LAUNCHCORE_KEY_PASSPHRASE`: every process of the user can see it.
Never commit a passphrase file (`*.passphrase` is git-ignored).

The key tools need `cryptography`, `argon2-cffi` and `keyring`. They are in
`tools/requirements.txt`, so `build.py` installs them into `.venv`, and
LaunchCore's tools use that environment instead of making their own.

## The vehicle's E2E key

Create the vehicle's secret once, inside the team key file. This changes
`keys/seds-signing.lckey` in **LaunchCore**, so commit it there and move the
pin:

```sh
.venv/bin/python <LaunchCore>/tools/launchcore_keys.py add-secret \
    --key-file <LaunchCore>/keys/seds-signing.lckey --name e2e-h7-prototype
```

Hosts that talk to the board (h7-ui, the ground station) need the same key as
a 64-hex-digit file:

```sh
.venv/bin/python <LaunchCore>/tools/launchcore_keys.py export-secret \
    --key-file <LaunchCore>/keys/seds-signing.lckey --name e2e-h7-prototype --output ~/h7-keys/e2e.key
ui/target/release/h7-ui --encrypt --key-file ~/h7-keys/e2e.key
```

The exported file is plaintext (mode 600). Keep it outside every repository
and off shared disks.

## Build and flash a flight image

```sh
./build.py build --flight --encryption --app-version 1.3.0
./build.py flash --flight --no-build --provision-e2e e2e-h7-prototype
```

The build goes in `build/Flight`, a separate CMake cache. It's a Release build
with `-DH7_FLIGHT_BUILD=ON -DH7_SIGNING=ON`.

`flash` runs LaunchCore's `launchcore_flash.py` with these stages:

1. The bootloader goes over SWD.
2. The slot-A image goes over LCRP. The tool first checks the image's
   signature key against the bootloader's (from CAPS).
3. A provisioning record goes to the bootloader. It holds `e2e-key` (the
   named secret) and `e2e-key-id` (`0x48370001`), is signed with the team key,
   and is bound to this MCU's UID. Its sequence number is one higher than the
   board's current record.
4. The tool checks the record's SHA-256 digest, then resets the board.

To re-provision a board without reflashing it:
`./build.py flash --flight --no-build --stage provision --provision-e2e <secret>`.
Add `--dry-run` to any `flash` command to print every step without touching the
board.

### What build.py checks

Before configuring, `build.py` refuses:

- `--no-sign`, because a flight bootloader is always a signing one;
- `--key-file`, because flight images carry no E2E key;
- `--no-watchdog`;
- `--test-crash-after-ms`.

CMake refuses `H7_FLIGHT_BUILD=ON` together with `H7_SIGNING=OFF`.

After the build, `build.py`:

- confirms the cache holds `H7_FLIGHT_BUILD=ON`, `H7_SIGNING=ON` and
  `CMAKE_BUILD_TYPE=Release`;
- runs `launchcore_sign.py verify` on both slot images and the bundle,
  against the trusted public keys;
- scans the bootloader, both images and the bundle for the bytes of
  `config/dev_e2e.key`.

`flash --flight --encryption` refuses to run without `--provision-e2e` (or a
`--provision-entry e2e-key=...`).

An encrypted flight image on a board with no provisioned key keeps SEDSnet
off. The rest of the application runs, and the watchdog stays fed, so the
image isn't rolled back. `g_h7_e2e_key_source` reads 0, and
`g_h7_e2e_provision_status` holds the lookup result. Provision the board over
LCRP to fix it.

## Other keys, rotation, revocation

- `--signing-key <file.lckey>` signs with another key file, and
  `--public-key <file.pub>` (repeatable, newest first, up to four) sets the
  keys the signing bootloader trusts. Both default to LaunchCore's team key.
  The build fails if the signatures don't verify with the trusted keys.
- Rotating or revoking the team key is a team-wide procedure. The new key ships
  in a transition bootloader that trusts both keys. See LaunchCore
  `docs/key_management.md`.
- A lost board exposes no signing key, because boards hold only the public
  key. Its E2E key is in the provisioning record, which RDP protects; see
  [flash-protection.md](flash-protection.md). Rotate that vehicle's secret if
  the board was not at RDP 1.
