#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Generate C++, Java and Python source, the topic registry and catalog, and the Avro schemas and encoder of external topics, from a
pubsub_itc_fw DSL schema."""

import argparse
import sys
from pathlib import Path

# The dsl package is in the python directory. The build runs this script with that directory on PYTHONPATH; to run it by
# hand, set PYTHONPATH the same way, for example PYTHONPATH=python from the project root.
from dsl.loader import load
from dsl.errors import DslError
from dsl.validator import Validator
from dsl.generator_avro import AvroEncoderGenerator, AvroSchemaGenerator
from dsl.generator_cpp import CppGenerator
from dsl.generator_java import JavaGenerator
from dsl.generator_python import PythonGenerator
from dsl.generator_topics import TopicsGenerator
from dsl.ast import ExternalTopicDecl, TopicDecl


def argument_parser() -> argparse.ArgumentParser:
    """The command line: the schema, and one or more outputs to write from it."""
    parser = argparse.ArgumentParser(
        description="Generate C++, Java and/or Python source from a DSL schema. "
                    "At least one output must be specified."
    )
    parser.add_argument("input", help="Input .dsl schema file")

    cpp_group = parser.add_argument_group("C++ output")
    cpp_group.add_argument("--cpp", metavar="OUTPUT",
                           help="Output .hpp file to write")
    cpp_group.add_argument("--namespace",
                           help="C++ namespace for generated code (required with --cpp)")
    cpp_group.add_argument("--pdu-id-enum", action="store_true",
                           help="Pdu-id-enum mode: enforce that a 'PduId' enum exists and "
                                "every message id references it via PduId.EntryName syntax. "
                                "Generates the PduId enum as a framework enum class. (This is "
                                "the pdu-id registry, not the pub/sub topic catalog.)")

    java_group = parser.add_argument_group("Java output")
    java_group.add_argument("--java", metavar="OUTPUT",
                            help="Output .java file to write")
    java_group.add_argument("--package", default="",
                            help="Java package declaration (e.g. com.example.app). "
                                 "Omit for no package.")

    python_group = parser.add_argument_group("Python output")
    python_group.add_argument("--python", metavar="OUTPUT",
                              help="Output .py file to write: a plain Python module, standard library only")

    topics_group = parser.add_argument_group("Topic catalog output")
    topics_group.add_argument("--topics-registry", metavar="OUTPUT",
                              help="Output .hpp file for the generated topic registry "
                                   "(Topic enum + pdu-id/topic membership table). "
                                   "Requires --namespace.")
    topics_group.add_argument("--topics-catalog", metavar="OUTPUT",
                              help="Output .md file for the human-readable topic catalog.")

    avro_group = parser.add_argument_group("External topic output", "For a schema that declares an external_topic, and only for one")
    avro_group.add_argument("--avro-encoder", metavar="OUTPUT",
                            help="Output .hpp file holding the external topics, and the structs and functions that encode their messages. "
                                 "Requires --namespace and --avro-namespace.")
    avro_group.add_argument("--avro-schema-dir", metavar="DIR",
                            help="Directory to write the Avro schema of each external topic's message to, as <message>.avsc, and a list of the "
                                 "topics, external_topics.toml. "
                                 "Requires --avro-namespace.")
    avro_group.add_argument("--avro-namespace", help="Avro namespace of the types in the schemas; Java programs generated from them use it as the package.")

    parser.add_argument("--include-dir", action="append", default=[], dest="include_dirs", metavar="DIR",
                    help="Extra directory searched when resolving `include` directives (repeatable). "
                         "Lets a source .dsl include a .dsl generated into the build tree.")

    return parser


def venue_outputs(args: argparse.Namespace) -> bool:
    """Whether the command line asks for any output that only a schema of the venue's own messages can give."""
    return bool(args.cpp or args.java or args.python or args.topics_registry or args.topics_catalog)


def check_arguments(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """Stop with a usage error if the options given do not make sense together."""
    if not (venue_outputs(args) or args.avro_encoder or args.avro_schema_dir):
        parser.error("at least one output (--cpp, --java, --python, --topics-registry, --topics-catalog, --avro-encoder, --avro-schema-dir) "
                 "must be specified")
    if args.avro_encoder and not args.namespace:
        parser.error("--namespace is required when --avro-encoder is specified")
    if (args.avro_schema_dir or args.avro_encoder) and not args.avro_namespace:
        parser.error("--avro-namespace is required when --avro-schema-dir or --avro-encoder is specified")
    if args.cpp and not args.namespace:
        parser.error("--namespace is required when --cpp is specified")
    if args.topics_registry and not args.namespace:
        parser.error("--namespace is required when --topics-registry is specified")
    if args.pdu_id_enum and not args.cpp:
        parser.error("--pdu-id-enum is only valid with --cpp")
    if args.package and not args.java:
        parser.error("--package is only valid with --java")


def write(path_text: str, text: str) -> None:
    """Write one generated file, creating its directory if needed."""
    path = Path(path_text)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def check_outputs_suit_schema(args: argparse.Namespace, schema, input_path: Path) -> None:
    """Stop if an output asked for cannot be made from this kind of schema: the messages of external topics have no ids and
    are never sent as PDUs, and the venue's own messages have no Avro schema."""
    if any(isinstance(declaration, ExternalTopicDecl) for declaration in schema.declarations):
        if venue_outputs(args):
            print(f"{input_path}: declares an external_topic, so only --avro-encoder and --avro-schema-dir can be made from it", file=sys.stderr)
            sys.exit(1)
    elif args.avro_encoder or args.avro_schema_dir:
        print(f"{input_path}: no 'external_topic' declaration found; nothing to generate for --avro-encoder/--avro-schema-dir", file=sys.stderr)
        sys.exit(1)


def write_outputs(args: argparse.Namespace, schema, input_path: Path) -> None:
    """Write each output the command line asked for, from the checked schema."""
    if args.avro_encoder or args.avro_schema_dir:
        avro_schemas = AvroSchemaGenerator(avro_namespace=args.avro_namespace, source=input_path.name).emit(schema)
        if args.avro_encoder:
            write(args.avro_encoder, AvroEncoderGenerator(namespace=args.namespace, schemas=avro_schemas).emit(schema))
        if args.avro_schema_dir:
            for message_name, text in avro_schemas.items():
                write(str(Path(args.avro_schema_dir) / f"{message_name}.avsc"), text)
            write(str(Path(args.avro_schema_dir) / "external_topics.toml"), AvroSchemaGenerator.emit_topics(schema))
    if args.cpp:
        write(args.cpp, CppGenerator(namespace=args.namespace).emit(schema, pdu_id_enum=args.pdu_id_enum))
    if args.java:
        java_generator = JavaGenerator(class_name=Path(args.java).stem, package_name=args.package)
        write(args.java, java_generator.emit(schema))
    if args.python:
        write(args.python, PythonGenerator(source_name=input_path.name).emit(schema))
    if args.topics_registry or args.topics_catalog:
        if not any(isinstance(declaration, TopicDecl) for declaration in schema.declarations):
            print(f"{input_path}: no 'topic' declarations found; nothing to generate for "
                  f"--topics-registry/--topics-catalog", file=sys.stderr)
            sys.exit(1)
        topics_generator = TopicsGenerator(namespace=args.namespace or "")
        if args.topics_registry:
            write(args.topics_registry, topics_generator.emit_registry(schema, input_path.name))
        if args.topics_catalog:
            write(args.topics_catalog, topics_generator.emit_catalog(schema, input_path.name))


def main() -> None:
    """Read and check the schema, then write the outputs the command line asks for."""
    parser = argument_parser()
    args = parser.parse_args()
    check_arguments(parser, args)

    input_path = Path(args.input)
    try:
        schema = load(input_path, include_dirs=args.include_dirs)
        Validator(schema).validate(pdu_id_enum=bool(args.pdu_id_enum))
    except DslError as error:
        print(f"{input_path}: {error}", file=sys.stderr)
        sys.exit(1)

    check_outputs_suit_schema(args, schema, input_path)
    write_outputs(args, schema, input_path)


if __name__ == "__main__":
    main()
