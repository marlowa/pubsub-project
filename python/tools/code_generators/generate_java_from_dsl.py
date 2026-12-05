#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Generate a Java source file from a pubsub_itc_fw DSL schema."""

import argparse
import sys
from pathlib import Path

# The dsl package is in the python directory. The build runs this script with that directory on PYTHONPATH; to run it by
# hand, set PYTHONPATH the same way, for example PYTHONPATH=python from the project root.
from dsl.loader import load
from dsl.errors import DslError
from dsl.validator import Validator
from dsl.generator_java import JavaGenerator


def main():
    """Read and check the schema, then write the Java class it describes, named after the output file."""
    parser = argparse.ArgumentParser(description="Generate Java source file from DSL schema")
    parser.add_argument("input", help="Input .dsl schema file")
    parser.add_argument("output", help="Output .java file to write")
    parser.add_argument(
        "--package",
        default="",
        help="Java package declaration (e.g. com.example.app). Omit for no package.",
    )
    args = parser.parse_args()

    input_path = Path(args.input)
    output_path = Path(args.output)
    class_name = output_path.stem

    try:
        schema = load(input_path)
        Validator(schema).validate()
    except DslError as error:
        print(f"{input_path}: {error}", file=sys.stderr)
        sys.exit(1)

    generator = JavaGenerator(class_name=class_name, package_name=args.package)
    output_path.write_text(generator.emit(schema), encoding="utf-8")


if __name__ == "__main__":
    main()
