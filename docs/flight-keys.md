# Flight keys

The repository has two development keys:

| File | What it is | Compiled into | Also needed by |
|---|---|---|---|
| `config/dev_bootloader_signing.key` | HMAC-SHA256 key that signs bootloader-update bundles (`.lcbundle`) | the bootloader (it verifies bundles with it) | whoever builds bootloader bundles |
| `config/dev_e2e.key` | SEDSnet end-to-end key (key id `0x48370001`) | the application, when built with `--encryption` | the host: `h7-ui --key-file`, the ground station |

Everyone with a copy of the repository has these keys. With them, anyone can
sign a bootloader the board will accept, or read and inject SEDSnet traffic.
They are for bench work only. A **flight build** uses keys kept outside the
repository, and `build.py` refuses to make one with the development keys.

## Generate the keys

```sh
mkdir -p ~/h7-keys && chmod 700 ~/h7-keys
./build.py keygen --output ~/h7-keys/signing.key
./build.py keygen --output ~/h7-keys/e2e.key
```

`keygen` writes 32 random bytes as 64 hex digits, with mode 600. It never
overwrites an existing file and refuses any path inside the repository. It
prints only the path and a **fingerprint**: the first 16 hex digits of the
SHA-256 of the key text. A fingerprint is safe to share. Record it with the
vehicle's release notes so later builds can be matched to their key.

LaunchCore's `tools/sign_bootloader.py keygen --output <file>` makes the same
file format and works too.

## Store the keys

- Keep them outside the repository, for example in `~/h7-keys/`: mode 600 for
  the files, 700 for the directory. `*.key` is git-ignored, except for the two
  development keys, as a second line of defence.
- Back them up offline, for example on an encrypted USB drive or in the team
  password manager. If the signing key is lost, bootloaders can only be
  replaced over SWD. If the E2E key is lost, the host can't talk to the board
  until a new application is installed over ST-Link recovery.
- The signing key is only needed on the machine that builds flight releases.
  The E2E key is needed there, and on every host that talks to the board
  (h7-ui, the ground station).
- Never paste a key into an issue, chat, CI log or command line. Pass key
  *paths*: `build.py` never prints key material.

## Build a flight image

```sh
./build.py build --flight --encryption \
    --signing-key ~/h7-keys/signing.key --key-file ~/h7-keys/e2e.key \
    --app-version 1.3.0
```

A flight build goes in `build/Flight`, a separate CMake cache. It is a Release
build with `-DH7_FLIGHT_BUILD=ON`.

### Checks before configuring

`tools/flight_keys.py` runs these checks. Each failure stops the build, and the
error message names the file but never shows its contents.

- `--signing-key` is given. With `--encryption`, `--key-file` is given too.
- Each key is a regular file outside the repository. Symbolic links are
  resolved first, so a link pointing into `config/` is refused.
- On POSIX, each key is owned by you and is not accessible by group or others.
  For example, mode 644 is refused with a `chmod 600` hint.
- Each key holds exactly 64 hex digits and is not all 0x00 or all 0xFF.
- Neither key is a development key, wherever it is stored. This is checked by
  fingerprint, against the files in `config/` and against fingerprints pinned
  in `tools/flight_keys.py`. A file named `dev_*.key` is also refused.
- The signing key and the E2E key are different.
- `--no-watchdog` is refused.
- Without `--encryption`, the build continues with a warning that the link is
  not end-to-end encrypted.

### Checks in CMake

`cmake/flight_keys.cmake`, with `H7_FLIGHT_BUILD=ON`, repeats the checks for
the in-tree path and the development-key fingerprint. It also requires
`CMAKE_BUILD_TYPE=Release`. These checks run even for a direct configure:

```sh
cmake -S . -B build/Flight -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/gcc-arm-none-eabi.cmake \
    -DCMAKE_BUILD_TYPE=Release -DH7_FLIGHT_BUILD=ON -DH7_ENABLE_ENCRYPTION=ON \
    -DH7_BOOTLOADER_SIGNING_KEY_FILE=$HOME/h7-keys/signing.key \
    -DH7_ENCRYPTION_KEY_FILE=$HOME/h7-keys/e2e.key
```

### Checks after the build

`build.py flight_post_checks` confirms these points:

- `CMakeCache.txt` has `H7_FLIGHT_BUILD=ON`, `CMAKE_BUILD_TYPE=Release` and
  exactly the checked key paths.
- No artifact contains a development key's bytes. The artifacts checked are
  the bootloader `.bin`, both slot images and the bundle.
- The bootloader bundle verifies with the flight signing key. This uses
  LaunchCore's `sign_bootloader.py verify`, which prints only valid or invalid.

The build then sets `build/Flight` to mode 700. **`build/Flight` contains the
keys**: the generated key sources, and the binaries themselves. Treat it like
the key files, and delete it with `./build.py clean --flight` when you no
longer need it.

### Install a flight build

```sh
./build.py flash --flight --no-build                     # SWD bootloader + LCRP app
./build.py ota --flight --port /dev/ttyACM0 --encrypt --key-file ~/h7-keys/e2e.key
```

## Rotation

### When to rotate

Rotate both keys:

- when a key file may have leaked;
- when anyone who had a key leaves the team;
- when a board left your control while at RDP level 0, because at that level
  the signing key can be read out of internal flash over SWD (see
  [flash-protection.md](flash-protection.md));
- otherwise, once per season.

### Signing key

The running bootloader verifies a bundle against the key compiled into
**itself**. So rotating the signing key means installing a bootloader that
contains the new key. There are two ways to do it.

1. **Over SWD (simplest; the board is on the bench).** Build with the new key,
   then run `./build.py flash --flight --stage bootloader --no-build`. The new bootloader
   carries the new key, and later bundles are signed with it.
2. **Over the air.** You need a transition bundle: a bootloader built with the
   *new* key, signed with the *old* key.

   a. Build the new bootloader: run `./build.py build --flight ...` with
      `--signing-key ~/h7-keys/signing-new.key` and a higher
      `--bootloader-version`.

   b. Re-sign that bootloader with the old key, using LaunchCore's tools:

      ```sh
      LC=build/Flight/_deps/sedslaunchcore-src
      python3 $LC/tools/sign_bootloader.py sign --key-file ~/h7-keys/signing-old.key \
          --bootloader build/Flight/H7-PrototypeBootloader.bin --max-size 0x20000 \
          --output build/Flight/transition.sig
      python3 $LC/tools/mkbundle.py --bootloader build/Flight/H7-PrototypeBootloader.bin \
          --bootloader-version <N> --bootloader-signature build/Flight/transition.sig \
          --output build/Flight/transition.lcbundle
      python3 $LC/tools/sign_bootloader.py verify --key-file ~/h7-keys/signing-old.key \
          --bundle build/Flight/transition.lcbundle
      ```

   c. Package it with `tools/mkpackage.py --bootloader-bundle
      build/Flight/transition.lcbundle`, and send it as a bootloader OTA.

   d. After the update, run the bring-up step for bootloader self-update
      ([bringup.md](bringup.md)) again. Then destroy the old key.

### E2E key

The application and the host must change together. The whole stack is updated
at once, so no mixed-key operation is needed.

1. Build the application with the new `--key-file`.
2. Send it over OTA in a session that still uses the **old** key:
   `--key-file ~/h7-keys/e2e-old.key`.
3. After the reset, switch h7-ui and the ground station to the new key.

The new image confirms itself through the 10 s fallback even while the host
still holds the old key. Have the new key ready on the host before sending
the update. LCRP recovery over the ST-Link (`./build.py flash --stage app`)
doesn't depend on any key, so it always works as a way back.

## Decisions for Rylan

- Should a flight build **require** `--encryption`? It currently only warns.
- One key pair per vehicle, or one per board? Per-board keys limit the damage
  if one board is read out at RDP 0, but every board then needs its own build.
- Where does the offline backup live, and who holds the copies?
