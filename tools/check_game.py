"""Check that game/ holds an extracted Fable III disc the manifest was made for.

    python tools/check_game.py

Function boundaries in fable_3_manifest.toml are addresses inside one specific
default.xex; a different build of the executable would recompile into a broken
game, so a hash mismatch stops the build.
"""
import hashlib
import sys
from pathlib import Path

# Fable III (World), title 4D5308D6, media D99E18E7, version 0.0.0.3,
# built 2010-09-10 (the same xex ships on the multi-language disc).
EXPECTED_XEX_SHA256 = "fc725386570788ee08b72a3bff06cf8227c17922e322fe45860348dda31ddd54"

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / "game"


def main():
    xex = GAME / "default.xex"
    if not xex.is_file() or not (GAME / "data").is_dir():
        sys.exit("check_game: game\\default.xex and game\\data\\ not found.\n"
                 "Extract your own Fable III disc image into the 'game' folder first "
                 "(see README, 'Getting the game files').")
    digest = hashlib.sha256(xex.read_bytes()).hexdigest()
    if digest != EXPECTED_XEX_SHA256:
        sys.exit(f"check_game: game\\default.xex has SHA-256 {digest},\n"
                 f"expected {EXPECTED_XEX_SHA256}.\n"
                 "This recomp only supports that version of the executable.")
    print("check_game: default.xex OK")


if __name__ == "__main__":
    main()
