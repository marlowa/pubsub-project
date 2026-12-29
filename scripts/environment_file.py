# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Reads an environment file, and checks which machine each program is on.

environments/dev.toml holds every setting. Any other environment's file says starts_from = "dev.toml" at its top, and holds only what is
different there. The two are combined as follows:

- A table changes only the settings it names. A list is replaced whole, and so is the machines table.
- leaves_out names the programs, and the sections of settings, that the environment does not have. A program is taken out of the
  components, the order of starting and the certificates, together with its own section of settings.
- A setting that dev.toml does not have is refused, because it is probably a spelling mistake.
- dev.toml lists, in [each_environment_gives_its_own], the settings whose development values must never be used anywhere else, such as
  passwords and addresses. An environment that has one of those and has not given its own value is refused.

Every script that needs an environment's settings reads them with this module, so that all of them see the same ones.
"""

from __future__ import annotations

import copy
import fnmatch
import json
from pathlib import Path
from typing import Any, NamedTuple

from toml_parser import read_toml


# The settings that say how the file is to be read. They are not settings of the venue, and are not among those returned.
_STARTS_FROM = "starts_from"
_LEAVES_OUT = "leaves_out"
_GIVES_ITS_OWN = "each_environment_gives_its_own"

# What an environment that starts from another may have although dev.toml does not: the mark of a file that is only an example.
_ONLY_IN_THE_OTHERS = {"env.placeholder"}

# The endings that tell the two instances of one program apart.
_INSTANCE_ENDINGS = (("_primary", "_secondary"), ("_a", "_b"))

# The programs that must share a machine, because each order crosses between them twice.
_ON_ONE_MACHINE = (("sequencer_primary", "matching_engine_primary"), ("sequencer_secondary", "matching_engine_secondary"))


class EnvironmentFileError(Exception):
    """An environment file that cannot be used. The message says what is wrong with it."""


class Environment(NamedTuple):
    """An environment's settings, and where they came from."""

    # Every setting, as nested tables.
    settings: dict[str, Any]
    # For each setting's full name, the file its value came from.
    sources: dict[str, str]
    # The configuration files, relative to the installation, of the programs that this environment leaves out.
    configurations_left_out: list[str]


def setting_names(table: dict[str, Any], prefix: str = "") -> dict[str, Any]:
    """Every setting in the table and the tables inside it, by full name, such as sequencer_primary.peer_host. A list is one setting."""
    names: dict[str, Any] = {}
    for key, value in table.items():
        name = f"{prefix}.{key}" if prefix else key
        if isinstance(value, dict):
            names.update(setting_names(value, name))
        else:
            names[name] = value
    return names


def _apply(settings: dict[str, Any], changes: dict[str, Any], prefix: str = "") -> list[str]:
    """Puts the changes into the settings, and returns what is wrong with them, one sentence each."""
    faults: list[str] = []
    for key, value in changes.items():
        name = f"{prefix}.{key}" if prefix else key
        if name == "machines":
            settings[key] = copy.deepcopy(value)
        elif name in _ONLY_IN_THE_OTHERS:
            settings[key] = value
        elif key not in settings:
            faults.append(f"{name} is not in the file it starts from")
        elif isinstance(value, dict) and isinstance(settings[key], dict):
            faults.extend(_apply(settings[key], value, name))
        elif type(value) is not type(settings[key]):
            faults.append(f"{name} is not the same kind of value as in the file it starts from")
        else:
            settings[key] = copy.deepcopy(value)
    return faults


def _leave_out(settings: dict[str, Any], names: list[str]) -> tuple[list[str], list[str]]:
    """Takes the named programs and sections out of the settings. Returns the configuration files of the programs, and what is wrong."""
    configurations: list[str] = []
    faults: list[str] = []
    for name in names:
        component = settings["components"].pop(name, None)
        section = settings.pop(name, None)
        if component is None and section is None:
            faults.append(f"{_LEAVES_OUT} names {name}, which is neither a program nor a section of the file it starts from")
            continue
        if component is not None and "config" in component:
            configurations.append(component["config"])
        settings.get("tls", {}).pop(name, None)
        settings["startup_order"]["components"] = [other for other in settings["startup_order"]["components"] if other != name]
    return configurations, faults


def _is_given(name: str, given: set[str]) -> bool:
    """Whether the environment's own file gives the setting. The machines table counts as given when any machine is."""
    return name in given or (name.startswith("machines.") and any(other.startswith("machines.") for other in given))


def read_environment(path: Path) -> Environment:
    """The environment described by the file at path, combined with the file it starts from if it names one.

    Raises EnvironmentFileError, naming every fault found, if the two cannot be combined or a value that the environment must give for
    itself is missing."""
    path = Path(path)
    own = read_toml(path)
    starts_from = own.pop(_STARTS_FROM, None)
    leaves_out = own.pop(_LEAVES_OUT, [])
    if starts_from is None:
        own.pop(_GIVES_ITS_OWN, None)
        if leaves_out:
            raise EnvironmentFileError(f"{path}: {_LEAVES_OUT} has a meaning only in a file that says {_STARTS_FROM}")
        return Environment(own, dict.fromkeys(setting_names(own), path.name), [])

    first_path = path.parent / starts_from
    if not first_path.is_file():
        raise EnvironmentFileError(f"{path}: {_STARTS_FROM} names {starts_from}, and there is no such file beside it")
    settings = read_toml(first_path)
    if _STARTS_FROM in settings:
        raise EnvironmentFileError(f"{path}: {_STARTS_FROM} names {starts_from}, which itself starts from another file")
    must_be_given = settings.pop(_GIVES_ITS_OWN, {}).get("settings", [])

    configurations, faults = _leave_out(settings, leaves_out)
    faults += _apply(settings, own)
    given = set(setting_names(own))
    names = setting_names(settings)
    faults += [f"{name} must be given for this environment, and only {starts_from} gives it" for name in sorted(names)
               if not _is_given(name, given) and any(fnmatch.fnmatchcase(name, pattern) for pattern in must_be_given)]
    if faults:
        raise EnvironmentFileError(f"{path} cannot be used:\n  " + "\n  ".join(faults))
    sources = {name: path.name if _is_given(name, given) else first_path.name for name in names}
    return Environment(settings, sources, configurations)


def _runs_on_a_machine(component: dict[str, Any]) -> bool:
    """Whether the component is one of the venue's own programs. Prometheus, and the Kafka and schema registry that a development machine
    runs for itself, are not, and are not listed under any machine."""
    return "binary" in component or "jar" in component


def _instance_pairs(names: list[str]) -> list[tuple[str, str]]:
    """The two instances of each program that has two."""
    return [(name, name[:-len(first)] + second) for name in names for first, second in _INSTANCE_ENDINGS
            if name.endswith(first) and name[:-len(first)] + second in names]


def layout_faults(settings: dict[str, Any]) -> list[str]:
    """What is wrong with the placing of the programs on machines, one sentence for each fault, each naming the program, the machine and
    the rule (docs/availability/wal_and_ha.md, "Which programs share a machine")."""
    machines = settings.get("machines", {})
    programs = [name for name, component in settings["components"].items() if _runs_on_a_machine(component)]
    placed: dict[str, list[str]] = {}
    for machine, entry in machines.items():
        for name in entry.get("components", []):
            placed.setdefault(name, []).append(machine)

    faults = [f"{name} is on {' and on '.join(placed[name]) if name in placed else 'no machine'}: every program must be on exactly one machine"
              for name in programs if len(placed.get(name, [])) != 1]
    faults += [f"{name} is listed on {on[0]}, and the environment has no such program" for name, on in placed.items() if name not in programs]
    if faults:
        return faults

    where = {name: on[0] for name, on in placed.items()}
    faults += [f"{first} is on {where[first]} and {second} is on {where[second]}: the two must be on the same machine"
               for first, second in _ON_ONE_MACHINE if first in where and second in where and where[first] != where[second]]
    if len(machines) > 1:
        faults += [f"{first} and {second} are both on {where[first]}: the two instances of a program must be on different machines"
                   for first, second in _instance_pairs(programs) if where[first] == where[second]]
        faults += [f"witness and {arbiter} are both on {where[arbiter]}: the witness must not share a machine with an arbiter"
                   for arbiter in ("arbiter_primary", "arbiter_secondary") if arbiter in where and where.get("witness") == where[arbiter]]
    return faults


def check_layout(settings: dict[str, Any], path: Path) -> None:
    """Raises EnvironmentFileError, naming every fault, if the programs are not on the machines they should be on."""
    faults = layout_faults(settings)
    if faults:
        raise EnvironmentFileError(f"{path} puts programs on the wrong machines:\n  " + "\n  ".join(faults))


def settings_with_sources(environment: Environment) -> str:
    """Every setting of the environment, one on each line, with the file its value came from. Passwords are left out."""
    lines = ["# Written by scripts/deploy.py: every setting this installation was deployed with, and the file each came from.",
             "# Nothing reads this file. To change a setting, change the environment file and deploy again."]
    for name, value in setting_names(environment.settings).items():
        is_password = name.startswith("development_passwords.") or name == "fix_credentials"
        lines.append(f"{name} = {'(a password, not shown)' if is_password else json.dumps(value)}   # {environment.sources[name]}")
    return "\n".join(lines) + "\n"
