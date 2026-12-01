#!/usr/bin/env python3
"""Sign the H7 slot images and the bootloader bundle in place, with one
passphrase prompt, then check every signature against the trusted public keys.

Run by the Release/flight build (cmake/launchcore_h7.cmake) after mkimage.py
and mkbundle.py. It uses LaunchCore's own signing modules (the fetched
checkout given by --launchcore), so the format is always the pinned one.

The passphrase comes from LaunchCore's usual sources, in order:
--passphrase-fd/--passphrase-file or LAUNCHCORE_KEY_PASSPHRASE_FD/_FILE (or
LAUNCHCORE_KEY_PASSPHRASE), then the OS password store when
`launchcore_keys.py remember` put it there, then the terminal.

Images are re-signed every run (they are rebuilt unsigned on every relink);
an image already signed by an earlier run is signed again.
"""
from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--launchcore", required=True, type=Path, help="LaunchCore checkout")
    parser.add_argument("--key-file", required=True, type=Path, help="encrypted .lckey file")
    parser.add_argument("--pub", action="append", required=True, type=Path,
                        help="trusted public key (.pub); every signature must verify with one")
    parser.add_argument("--image", action="append", default=[], type=Path)
    parser.add_argument("--bundle", action="append", default=[], type=Path)
    parser.add_argument("--stamp", type=Path, help="touched after a successful run")
    parser.add_argument("--passphrase-fd", type=int)
    parser.add_argument("--passphrase-file", type=Path)
    parser.add_argument("--no-keyring", action="store_true")
    args = parser.parse_args(argv)

    tools = (args.launchcore / "tools").resolve()
    sys.path.insert(0, str(tools))
    import launchcore_venv  # noqa: E402  (LaunchCore)
    import launchcore_keystore as keystore  # noqa: E402
    modules = ["cryptography"]
    if not (keystore.disabled(args.no_keyring)
            or keystore.has_explicit_passphrase(args.passphrase_fd, args.passphrase_file)):
        modules.append("keyring")
    try:
        launchcore_venv.ensure(modules, __file__, sys.argv[1:] if argv is None else argv)
    except launchcore_venv.BootstrapError as error:
        print(f"sign_release: {error}", file=sys.stderr)
        return 2
    import launchcore_keyfile as keyfile  # noqa: E402
    import launchcore_signing as signing  # noqa: E402

    try:
        public = [keyfile.parse_public_key_text(p.read_text()) for p in args.pub]
        images = {path: path.read_bytes() for path in args.image}
        bundles = {path: path.read_bytes() for path in args.bundle}
        for path, data in images.items():  # refuse bad inputs before the passphrase
            signing.parse_image(data)
        for path, data in bundles.items():
            signing.parse_bundle(data)
        source = keyfile.PassphraseSource(fd=args.passphrase_fd, file=args.passphrase_file)
        with keystore.open_keys(args.key_file, source, keystore.store_for(args.no_keyring)) as keys:
            for path, data in images.items():
                path.write_bytes(signing.sign_image(data, keys, resign=True))
                print(f"sign_release: signed {path.name} (key id 0x{keys.key_id:08x})")
            for path, data in bundles.items():
                path.write_bytes(signing.sign_bundle(data, keys, resign=True))
                print(f"sign_release: signed the bootloader in {path.name} (key id 0x{keys.key_id:08x})")
        for path in images:
            if not signing.verify_image(path.read_bytes(), public):
                raise signing.SigningError(f"{path.name} does not verify with the trusted public keys "
                                           "(H7_SIGNING_KEY_FILE and H7_SIGNING_PUBLIC_KEYS disagree?)")
        for path in bundles:
            if not signing.verify_bundle(path.read_bytes(), public):
                raise signing.SigningError(f"{path.name} does not verify with the trusted public keys")
    except (signing.SigningError, keyfile.KeyFileError, ValueError, OSError) as error:
        print(f"sign_release: {error}", file=sys.stderr)
        return 1
    if args.stamp is not None:
        args.stamp.write_text("signed\n")
        os.utime(args.stamp)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
