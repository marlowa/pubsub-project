#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Checks the Avro schemas that the venue publishes outside itself against the versions already released, and releases a new
version. The rules are in section 6 of docs/pubsub/oar_external_stream.md.

The build runs it twice: early, for the rules this program checks itself, and again once the Java programs are built, with
--compatibility-checker, for Avro's own rules."""

import argparse
import subprocess
import sys
from pathlib import Path
from typing import List

# The dsl package is in the python directory. The build runs this script with that directory on PYTHONPATH; to run it by
# hand, set PYTHONPATH the same way, for example PYTHONPATH=python from the project root.
from dsl.ast import ExternalTopicDecl, MessageDecl
from dsl.generator_avro import AvroSchemaGenerator
from dsl.loader import load
from dsl.released_schemas import DeclaredSchema, check_declared_schema, check_released_files, release, released_versions
from dsl.validator import Validator

PROJECT_ROOT = Path(__file__).resolve().parents[3]

# Every DSL file that declares an external topic, with the Avro namespace its schema is generated in, which CMakeLists.txt
# gives the generator too.
EXTERNAL_TOPIC_FILES = (("applications/order_activity_recorder/order_events.dsl", "com.pubsub.order_events"),)


def declared_schemas(dsl_path: Path, avro_namespace: str) -> List[DeclaredSchema]:
    """The schema of each message an external topic in the file carries, as the build generates it."""
    tree = load(dsl_path)
    Validator(tree).validate()
    texts = AvroSchemaGenerator(avro_namespace=avro_namespace, source=dsl_path.name).emit(tree)
    versions = {declaration.name: declaration.metadata.get("version") for declaration in tree.declarations if isinstance(declaration, MessageDecl)}
    topics = [declaration for declaration in tree.declarations if isinstance(declaration, ExternalTopicDecl)]
    return [DeclaredSchema(topic.message, int(versions[topic.message]), texts[topic.message]) for topic in topics]


def check_with_avro(checker: Path, declared: DeclaredSchema, released_dir: Path, work_dir: Path) -> bool:
    """Runs the program that compares the declared schema with every released version by Avro's rules, in both directions."""
    work_dir.mkdir(parents=True, exist_ok=True)
    declared_path = work_dir / f"{declared.message}.avsc"
    declared_path.write_text(declared.text, encoding="utf-8")
    released = [str(path) for path in released_versions(released_dir, declared.message).values()]
    return subprocess.run(["java", "-jar", str(checker), str(declared_path), *released], check=False).returncode == 0


def argument_parser() -> argparse.ArgumentParser:
    """The command line."""
    parser = argparse.ArgumentParser(description="Check the Avro schemas published outside the venue against the versions already released.")
    parser.add_argument("--released-dir", type=Path, default=PROJECT_ROOT / "schemas" / "released",
                        help="directory of the released schemas (default: schemas/released)")
    parser.add_argument("--compatibility-checker", type=Path, metavar="JAR",
                        help="also compare each schema with every released version by Avro's own rules, with this program "
                             "(java/avro-schema-compatibility)")
    parser.add_argument("--release", action="store_true",
                        help="release the version the DSL file declares, if the checks pass: copy its schema into the released directory, "
                             "and record its digest. Requires --compatibility-checker")
    return parser


def main() -> int:
    """Makes the checks, and the release if asked."""
    parser = argument_parser()
    args = parser.parse_args()
    if args.release and args.compatibility_checker is None:
        parser.error("--release requires --compatibility-checker, so that nothing is released unchecked")

    problems = check_released_files(args.released_dir)
    schemas = [schema for dsl_path, namespace in EXTERNAL_TOPIC_FILES for schema in declared_schemas(PROJECT_ROOT / dsl_path, namespace)]
    for schema in schemas:
        problems += check_declared_schema(schema, args.released_dir)
    if args.compatibility_checker is not None:
        work_dir = args.compatibility_checker.resolve().parent / "declared-schemas"
        problems += [f"{schema.message}: not compatible with every released version by Avro's rules, as reported above"
                     for schema in schemas if not check_with_avro(args.compatibility_checker, schema, args.released_dir, work_dir)]
    for problem in problems:
        print(f"error: {problem}", file=sys.stderr)
    if problems:
        return 1

    for schema in schemas:
        released = released_versions(args.released_dir, schema.message)
        if schema.version in released:
            print(f"{schema.message}: version {schema.version} is released and unchanged")
        elif args.release:
            print(f"{schema.message}: version {schema.version} released as {release(schema, args.released_dir)}")
        else:
            print(f"{schema.message}: version {schema.version} is not released yet; {len(released)} earlier version(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
