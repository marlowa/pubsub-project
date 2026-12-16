# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The rules for changing the Avro schema of a message that has been released (docs/pubsub/oar_external_stream.md, section 6).

The directory schemas/released/ holds, for each message an external topic carries, one file for each version that has been
released: schemas/released/<message>/v<version>.avsc. Programs outside the venue are built with those files, so:

- a released file never changes. Beside the files, released_files.sha256 holds the SHA-256 digest of each, so that a change
  to one is found;
- a version that has been released is never declared differently: the schema the DSL file makes must be the released one;
- a new version only adds, at the end: fields at the end of a record, each with a default, and symbols at the end of an enum. It does add
  something: a change of nothing but descriptions is not a new version.

Avro's own rules are less strict than the last, and are checked separately, by the program in java/avro-schema-compatibility.
"""

import hashlib
import json
import re
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Set, Tuple

DIGESTS_FILE = "released_files.sha256"
_RELEASED_NAME = re.compile(r"v([1-9][0-9]*)\.avsc")


@dataclass(frozen=True)
class DeclaredSchema:
    """The schema the DSL file now declares for one message."""

    message: str
    version: int
    text: str


def digest(path: Path) -> str:
    """The SHA-256 digest of a file, in hexadecimal."""
    return hashlib.sha256(path.read_bytes()).hexdigest()


def released_versions(released_dir: Path, message: str) -> Dict[int, Path]:
    """The released files of a message, by version, lowest first."""
    found = {}
    for path in (released_dir / message).glob("*.avsc"):
        match = _RELEASED_NAME.fullmatch(path.name)
        if match:
            found[int(match.group(1))] = path
    return dict(sorted(found.items()))


def read_digests(released_dir: Path) -> Dict[str, str]:
    """The digest recorded for each released file, by its path below released_dir."""
    digests_path = released_dir / DIGESTS_FILE
    if not digests_path.exists():
        return {}
    recorded = {}
    for line in digests_path.read_text(encoding="utf-8").splitlines():
        if line.strip():
            value, name = line.split(maxsplit=1)
            recorded[name] = value
    return recorded


def check_released_files(released_dir: Path) -> List[str]:
    """What is wrong with the released files themselves: one changed, one missing, or one whose digest is not recorded."""
    if not released_dir.is_dir():
        return []
    problems = []
    recorded = read_digests(released_dir)
    present = {path.relative_to(released_dir).as_posix(): path for path in sorted(released_dir.rglob("*.avsc"))}
    for name, path in present.items():
        if not _RELEASED_NAME.fullmatch(path.name) or path.parent.parent != released_dir:
            problems.append(f"{name}: a released schema is named <message>/v<version>.avsc")
        elif name not in recorded:
            problems.append(f"{name}: {DIGESTS_FILE} has no digest for it; release a schema with --release, not by copying it")
        elif digest(path) != recorded[name]:
            problems.append(f"{name}: has been changed since it was released; a released schema never changes")
    problems += [f"{name}: is recorded in {DIGESTS_FILE} and is missing" for name in recorded if name not in present]
    return problems


def check_declared_schema(declared: DeclaredSchema, released_dir: Path) -> List[str]:
    """What is wrong with the schema the DSL file now declares, compared with the released versions of it."""
    released = released_versions(released_dir, declared.message)
    highest = max(released, default=0)
    if list(released) != list(range(1, highest + 1)):
        return [f"{declared.message}: the released versions are {list(released)}; they should be numbered from 1 with none left out"]
    if declared.version < highest:
        return [f"{declared.message}: declares version {declared.version}, and version {highest} has been released"]
    if declared.version == highest:
        unchanged = released[highest].read_text(encoding="utf-8") == declared.text
        return [] if unchanged else [f"{declared.message}: version {highest} has been released and its schema has changed since; "
                                     f"a change needs version {highest + 1}"]
    if declared.version != highest + 1:
        return [f"{declared.message}: declares version {declared.version}; the next version is {highest + 1}"]
    return _problems_with_next_version(declared, released[highest], highest) if highest > 0 else []


def _problems_with_next_version(declared: DeclaredSchema, highest_released: Path, highest: int) -> List[str]:
    """What is wrong with a new version, compared with the highest released one."""
    earlier = json.loads(highest_released.read_text(encoding="utf-8"))
    if _without_descriptions(earlier) == _without_descriptions(json.loads(declared.text)):
        return [f"{declared.message}: version {declared.version} differs from version {highest} only in its descriptions. The schema registry takes the two "
                f"to be one version, so version {declared.version} could not be deployed. Change the descriptions together with the next change to the fields"]
    return [f"{declared.message}: version {declared.version} compared with version {highest}: {problem}"
            for problem in changes_other_than_additions(earlier, json.loads(declared.text))]


def release(declared: DeclaredSchema, released_dir: Path) -> Path:
    """Copies the declared schema into the released files and records its digest. The caller has checked it first, and
    that its version is not released already."""
    path = released_dir / declared.message / f"v{declared.version}.avsc"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(declared.text, encoding="utf-8")
    recorded = {**read_digests(released_dir), path.relative_to(released_dir).as_posix(): digest(path)}
    lines = [f"{value}  {name}\n" for name, value in sorted(recorded.items())]
    (released_dir / DIGESTS_FILE).write_text("".join(lines), encoding="utf-8")
    return path


def changes_other_than_additions(earlier: Any, later: Any) -> List[str]:
    """Every difference between two versions of a schema that is not a field added at the end of a record, with a default,
    or a symbol added at the end of an enum."""
    return _Comparison(_named_types(earlier), _named_types(later)).compare(earlier, later, "the event")


def _without_descriptions(schema: Any) -> Any:
    """A schema with the text that programs ignore taken out of it."""
    if isinstance(schema, list):
        return [_without_descriptions(node) for node in schema]
    if isinstance(schema, dict):
        return {name: _without_descriptions(node) for name, node in schema.items() if name != "doc"}
    return schema


def _named_types(schema: Any) -> Dict[str, Any]:
    """Every record and enum defined anywhere in a schema, by name. Avro writes the definition of a type where the type is
    first used, and only its name after that."""
    found: Dict[str, Any] = {}

    def collect(node: Any) -> None:
        if isinstance(node, list):
            for branch in node:
                collect(branch)
        elif isinstance(node, dict):
            if node["type"] in ("record", "enum"):
                found[node["name"]] = node
            for field in node.get("fields", []):
                collect(field["type"])
            if "items" in node:
                collect(node["items"])

    collect(schema)
    return found


class _Comparison:
    """Compares two versions of a schema, looking up each type given by name in the version it belongs to."""

    def __init__(self, earlier_types: Dict[str, Any], later_types: Dict[str, Any]) -> None:
        self._earlier_types = earlier_types
        self._later_types = later_types
        self._compared: Set[Tuple[str, str]] = set()

    def compare(self, earlier: Any, later: Any, where: str) -> List[str]:
        """The differences that are not allowed between a type in the earlier version and the same type in the later one."""
        if isinstance(earlier, str):
            earlier = self._earlier_types.get(earlier, earlier)
        if isinstance(later, str):
            later = self._later_types.get(later, later)
        if isinstance(earlier, list) and isinstance(later, list) and len(earlier) == len(later):
            return [problem for one, other in zip(earlier, later) for problem in self.compare(one, other, where)]
        if isinstance(earlier, dict) and isinstance(later, dict) and earlier["type"] == later["type"]:
            return self._compare_definitions(earlier, later, where)
        return [] if earlier == later else [f"the type of {where} has changed from {_describe(earlier)} to {_describe(later)}"]

    def _compare_definitions(self, earlier: Dict[str, Any], later: Dict[str, Any], where: str) -> List[str]:
        if earlier["type"] == "array":
            return self.compare(earlier["items"], later["items"], f"an entry of {where}")
        if earlier["name"] != later["name"]:
            return [f"the type of {where} has changed from {earlier['name']} to {later['name']}"]
        if earlier.get("namespace") != later.get("namespace"):
            return [f"the namespace of {earlier['name']} has changed"]
        if (earlier["name"], later["name"]) in self._compared:
            return []
        self._compared.add((earlier["name"], later["name"]))
        return self._compare_enums(earlier, later) if earlier["type"] == "enum" else self._compare_records(earlier, later)

    @staticmethod
    def _compare_enums(earlier: Dict[str, Any], later: Dict[str, Any]) -> List[str]:
        problems = _not_kept_in_place(earlier["symbols"], later["symbols"], f"the enum {earlier['name']}")
        if later.get("default") != earlier.get("default"):
            problems.append(f"the default of the enum {earlier['name']} has changed")
        return problems

    def _compare_records(self, earlier: Dict[str, Any], later: Dict[str, Any]) -> List[str]:
        record = earlier["name"]
        earlier_names = [field["name"] for field in earlier["fields"]]
        later_names = [field["name"] for field in later["fields"]]
        problems = _not_kept_in_place(earlier_names, later_names, f"the record {record}")
        if problems:
            return problems
        for one, other in zip(earlier["fields"], later["fields"]):
            where = f"{record}.{one['name']}"
            problems += self.compare(one["type"], other["type"], where)
            if ("default" in one, one.get("default")) != ("default" in other, other.get("default")):
                problems.append(f"the default of {where} has changed")
        problems += [f"the new field {record}.{field['name']} has no default"
                     for field in later["fields"][len(earlier_names):] if "default" not in field]
        return problems


def _not_kept_in_place(earlier_names: List[str], later_names: List[str], where: str) -> List[str]:
    """The first of the earlier names that the later version does not have in the same place, if there is one."""
    for position, name in enumerate(earlier_names):
        found = later_names[position] if position < len(later_names) else "nothing"
        if found != name:
            return [f"{where} had {name} in place {position + 1} and now has {found} there; "
                    "what is there already is never removed, renamed or moved, and additions go at the end"]
    return []


def _describe(schema: Any) -> str:
    """A type as it is named in a message: its own name, or its kind."""
    if isinstance(schema, list):
        return "a choice of " + " or ".join(_describe(branch) for branch in schema)
    if isinstance(schema, dict):
        return schema.get("name", schema["type"])
    return schema
