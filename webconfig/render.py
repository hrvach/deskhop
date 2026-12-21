#!/usr/bin/python3

# Takes a HTML file, outputs a minified and compressed version that self-decompresses when loaded.
# This way, the device config page can be fitted in a small 64 kB "flash" partition and distributed
# with the main binary.

import argparse
import base64
from pathlib import Path
import sys
import zlib

sys.dont_write_bytecode = True

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from jinja2 import Environment, FileSystemLoader
from form import *

# Input and output
TEMPLATE_PATH = SCRIPT_DIR / "templates"
INPUT_FILENAME = "main.html"
PACKER_FILENAME = "packer.j2"
OUTPUT_FILENAME = "config.htm"
OUTPUT_UNPACKED = "config-unpacked.htm"


def render(filename, *args, **kwargs):
    env = Environment(loader=FileSystemLoader(str(TEMPLATE_PATH)))
    template = env.get_template(filename)
    return template.render(*args, **kwargs)


def write_file(payload, path):
    with open(path, "w", encoding="utf-8") as file:
        file.write(payload)


def encode_file(payload):
    # Compress using raw DEFLATE
    compressed_data = zlib.compress(payload.encode("utf-8"))[2:-4]

    # Encode to base64
    base64_compressed_data = base64.b64encode(compressed_data).decode("utf-8")

    return base64_compressed_data


def main():
    parser = argparse.ArgumentParser(description="Render DeskHop WebConfig HTML files.")
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=Path.cwd(),
        help="Output directory for config.htm and config-unpacked.htm (defaults to CWD).",
    )
    args = parser.parse_args()
    out_dir = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    # Read main template contents
    webpage = render(
        INPUT_FILENAME,
        screen_A=output_A(),
        screen_B=output_B(),
        status=output_status(),
        config=output_config(),
    )

    uncompressed_len = len(webpage.encode("utf-8"))

    # Compress file and encode to base64
    encoded_data = {
        "payload": encode_file(webpage),
        "uncompressed_len": uncompressed_len,
    }

    # Tiny Inflate JS decoder (https://github.com/foliojs/tiny-inflate)
    # Decompress the data and replace existing HTML with the decoded version
    self_extracting_webpage = render(PACKER_FILENAME, encoded_data)

    # Write data to output filename
    write_file(self_extracting_webpage, out_dir / OUTPUT_FILENAME)

    # Write unpacked webpage
    write_file(webpage, out_dir / OUTPUT_UNPACKED)


if __name__ == "__main__":
    main()
