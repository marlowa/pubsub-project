#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
measurement_machine.py -- prepares this machine for measuring how long the venue takes to handle an order, puts the
machine back afterwards, and says which of the two conditions it is in.

Linux saves electricity by slowing a processor down, or putting it to sleep, whenever there is little work for it. That
is sensible for everyday use, but it makes the venue look several times slower than it is. Two settings control it. The
usual values of both are wrong for measuring, and a restart of the machine brings the usual values back.

THE FREQUENCY GOVERNOR. A processor can run at many speeds, called frequencies, and a slower one uses less electricity.
The part of the Linux kernel that chooses the speed is called cpufreq, and "governor" is its name for the rule by which
the speed is chosen. The name comes from the governor of a steam engine, the device made famous by James Watt, which
controls how fast the engine runs. Each processor has a governor, and two of them matter here:

  powersave     favours saving electricity. It is the usual setting on this machine. The processors then run well below
                their full speed for much of the time, so all the work the venue does on an order, such as reading the
                message, matching it and writing the reply, takes longer than it need.
  performance   favours speed. This is the one to measure with.

The kernel's own description is at https://docs.kernel.org/admin-guide/pm/cpufreq.html.

THE IDLE STATES. When a processor has nothing to do, Linux lets it sleep. There are several depths of sleep, which the
kernel calls idle states. The names shown by this script, such as C1_ACPI and C3_ACPI, are the names of those states, and
a higher number is a deeper sleep. A deeper sleep saves more electricity, and the processor takes longer to wake from it.
On this machine it takes 1 microsecond to wake from the lightest sleep, 127 microseconds from the next, and 1,048 from
the deepest.

An order passes through several programs, and through more than one thread in each. At each step the thread that has to
act next may be on a processor that has gone to sleep. With the deep idle states in use, much of the time measured is
then the time processors take to wake, and not the time the venue takes to do its work.

HOW MUCH THE TWO SETTINGS MATTER. Together they make the round trip of an order, from sending it to receiving the reply,
five to seven times longer. That was measured with this venue on 19 September 2026. Nothing reports an error when the
settings are wrong. The measurement runs as usual, and its figures are simply not true. That is why the scripts that
measure the venue ask this one about the state of the machine first.

WHY THE MACHINE IS NOT LEFT LIKE THIS. Keeping the processors fast and awake uses more electricity, and makes the machine
hotter and its fans louder, all the time. So use --on before a session of measuring, and --off after it.

WHAT --off PUTS BACK. Before --on changes anything, it writes the settings it finds to a file in the directory /run, and
--off puts those settings back. Linux empties /run whenever the machine starts, and a restart also undoes the changes
made by --on, so the file never describes changes that are no longer there. If the file is missing, --off sets the
powersave governor and allows every idle state, and says that it is doing so.

WHO CAN RUN IT. Changing the settings needs root, so --on and --off are run with sudo. Any user can run the script
without an option, which only reads the settings and reports them.

Usage:
  python3 scripts/measurement_machine.py                 say which condition the machine is in
  sudo python3 scripts/measurement_machine.py --on       prepare the machine for measuring
  sudo python3 scripts/measurement_machine.py --off      put the machine back
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path
from cpu_layout import online_processors

# Linux shows the settings of each processor as small files under this directory, one value to a file. Reading a file reads
# the setting, and writing to it changes the setting. They are not files on a disk: the kernel makes up their contents.
# This arrangement is called sysfs.
_CPU_BASE = Path("/sys/devices/system/cpu")

# --on switches off every idle state that a processor takes longer than this many microseconds to wake from. On this
# machine the light sleep takes 1 microsecond to wake from, which is too little to spoil a measurement, so it is left
# on. The next takes 127 microseconds, which does spoil one. 100 lies between the two.
_IDLE_LATENCY_LIMIT_US = 100

# The two governors, which are explained at the top of this file: the one to measure with, and the one that --off sets when
# there is no record of what was there before.
_MEASURING_GOVERNOR = "performance"
_DEFAULT_GOVERNOR = "powersave"

# Where --on writes the settings it found, for --off to put back. Linux empties /run whenever the machine starts, and the
# changes made by --on are lost at the same moment, so this file exists only while there is something to put back.
_SAVED_STATE = Path("/run/pubsub-measurement-machine.json")


def read_value(path: Path) -> str:
    """Returns the value in one of the kernel's settings files, or an empty string when the file cannot be read."""
    try:
        return path.read_text(encoding="utf-8").strip()
    except OSError:
        return ""


def write_value(path: Path, value: str) -> bool:
    """Writes a value to one of the kernel's settings files, which changes the setting. Returns False when it could not be
    written. The usual reason is that the script is not running as root."""
    try:
        path.write_text(value, encoding="utf-8")
        return True
    except OSError:
        return False


def time_to_wake(microseconds: int) -> str:
    """Returns how long a processor takes to wake from an idle state, in words."""
    if microseconds < 0:
        return "an unknown time to wake from"
    if microseconds == 0:
        return "no time to wake from"
    return f"{microseconds:,} microsecond{'' if microseconds == 1 else 's'} to wake from"


def governors() -> dict[int, str]:
    """Returns the name of the governor each processor uses, by processor number. A processor that does not report one is left
    out."""
    found: dict[int, str] = {}
    for processor in online_processors():
        value = read_value(_CPU_BASE / f"cpu{processor}" / "cpufreq" / "scaling_governor")
        if value:
            found[processor] = value
    return found


def idle_states(processor: int) -> list[dict]:
    """Returns the idle states of a processor, lightest sleep first. For each it gives:

    - state: the name of its directory, such as state2, which is needed to switch it on or off
    - name: the name the kernel gives it, such as C2_ACPI
    - latency_us: how many microseconds the processor takes to wake from it, or -1 when that cannot be read
    - disabled: True when it is switched off, so that the processor never enters it
    """
    states: list[dict] = []
    directory = _CPU_BASE / f"cpu{processor}" / "cpuidle"
    try:
        entries = sorted(entry for entry in directory.iterdir() if entry.name.startswith("state"))
    except OSError:
        return states
    for entry in entries:
        latency = read_value(entry / "latency")
        states.append({
            "state": entry.name,
            "name": read_value(entry / "name"),
            "latency_us": int(latency) if latency.isdigit() else -1,
            "disabled": read_value(entry / "disable") == "1",
        })
    return states


def describe_state() -> tuple[bool, list[str]]:
    """Says whether the machine is ready for measuring how long the venue takes, and if it is not, why.

    Returns True when it is ready, and a list of sentences that each describe one thing that is wrong. The list is empty
    when the machine is ready. Other scripts call this before they measure anything. It only reads the settings and never
    changes them, so any user can call it.
    """
    problems: list[str] = []

    using = governors()
    wrong = sorted(processor for processor, name in using.items() if name != _MEASURING_GOVERNOR)
    if not using:
        problems.append("no processor reports which frequency governor it uses, so this script cannot tell how fast the processors run")
    elif wrong:
        names = sorted({using[processor] for processor in wrong})
        problems.append(f"{len(wrong)} of the {len(using)} processors use the {' or '.join(names)} governor and not {_MEASURING_GOVERNOR}, "
                        f"so they do not run at their full speed")

    deep_and_enabled: dict[str, list[int]] = {}
    for processor in online_processors():
        for state in idle_states(processor):
            if state["latency_us"] > _IDLE_LATENCY_LIMIT_US and not state["disabled"]:
                deep_and_enabled.setdefault(f"{state['name']}, which takes {time_to_wake(state['latency_us'])},", []).append(processor)
    for description, processors in sorted(deep_and_enabled.items()):
        problems.append(f"the idle state {description} is in use on {len(processors)} processors, so work that arrives "
                        f"while a processor is in it waits that long")

    return not problems, problems


def warn_unless_ready(consequences: list[str]) -> None:
    """Prints a warning when the machine is not ready for measuring, and nothing when it is.

    The warning says what is wrong, then what that means for the output of the script that called this, and then how to put
    it right. The calling script supplies the middle part, as the lines in @p consequences.

    If the settings cannot be read, or hold something that is not a number where one is expected, nothing is printed and
    the calling script carries on. The warning is there to help, and failing to produce it is no reason to stop.
    """
    try:
        ready, problems = describe_state()
    except (OSError, ValueError):
        return
    if ready:
        return
    print("WARNING: with this machine's present processor settings, latency figures mean nothing:")
    for problem in problems:
        print(f"           {problem}")
    for line in consequences:
        print(f"         {line}")
    print("         To put it right, run: sudo python3 scripts/measurement_machine.py --on")
    print()


def save_current_state() -> None:
    """Writes the present settings to a file, so that --off can put back exactly what was there."""
    recorded = {
        "governors": {str(processor): name for processor, name in governors().items()},
        "disabled_idle_states": {
            str(processor): [state["state"] for state in idle_states(processor) if state["disabled"]]
            for processor in online_processors()
        },
    }
    try:
        _SAVED_STATE.write_text(json.dumps(recorded, indent=2), encoding="utf-8")
    except OSError as error:
        print(f"  note: the present settings could not be recorded in {_SAVED_STATE} ({error}); --off will set the usual values instead")


def apply_measuring_state() -> int:
    """Does the work of --on. It records the present settings, sets the performance governor on every processor, and switches
    off the idle states that take too long to wake from.

    Returns the exit status for the script: 0 when the machine is ready for measuring, and 1 when it is not.
    """
    if os.geteuid() != 0:
        print("This changes processor settings, so it has to run as root.")
        return 1

    save_current_state()

    changed_governor = 0
    for processor in online_processors():
        path = _CPU_BASE / f"cpu{processor}" / "cpufreq" / "scaling_governor"
        if read_value(path) != _MEASURING_GOVERNOR and write_value(path, _MEASURING_GOVERNOR):
            changed_governor += 1
    print(f"  governor    : changed to {_MEASURING_GOVERNOR} on {changed_governor} processors")

    disabled = 0
    for processor in online_processors():
        for state in idle_states(processor):
            if state["latency_us"] > _IDLE_LATENCY_LIMIT_US and not state["disabled"]:
                if write_value(_CPU_BASE / f"cpu{processor}" / "cpuidle" / state["state"] / "disable", "1"):
                    disabled += 1
    print(f"  idle states : switched off every one that takes more than {_IDLE_LATENCY_LIMIT_US} microseconds to wake from ({disabled} changes, counting "
          f"each processor separately)")

    return report_state()


def restore_previous_state() -> int:
    """Does the work of --off. It puts back the settings that --on recorded. If there is no record, it sets the powersave governor
    and allows every idle state.

    Returns the exit status for the script: 0 when it has run, and 1 when it is not running as root.
    """
    if os.geteuid() != 0:
        print("This changes processor settings, so it has to run as root.")
        return 1

    recorded: dict = {}
    if _SAVED_STATE.is_file():
        try:
            recorded = json.loads(_SAVED_STATE.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            recorded = {}
    if recorded:
        print(f"  putting back the settings recorded in {_SAVED_STATE}")
    else:
        print(f"  there is no record of the earlier settings in {_SAVED_STATE}, so the usual ones are set:")
        print(f"  the {_DEFAULT_GOVERNOR} governor, and every idle state in use")

    saved_governors = recorded.get("governors", {})
    saved_disabled = recorded.get("disabled_idle_states", {})

    for processor in online_processors():
        wanted = saved_governors.get(str(processor), _DEFAULT_GOVERNOR)
        path = _CPU_BASE / f"cpu{processor}" / "cpufreq" / "scaling_governor"
        if read_value(path) != wanted:
            write_value(path, wanted)

        should_be_off = set(saved_disabled.get(str(processor), []))
        for state in idle_states(processor):
            wanted_disabled = state["state"] in should_be_off
            if state["disabled"] != wanted_disabled:
                write_value(_CPU_BASE / f"cpu{processor}" / "cpuidle" / state["state"] / "disable",
                            "1" if wanted_disabled else "0")

    try:
        _SAVED_STATE.unlink()
    except OSError:
        pass

    return report_state(after_revert=True)


def report_state(after_revert: bool = False) -> int:
    """Prints the governor in use, each idle state and whether it is on, and whether the machine is ready for measuring.

    Returns the exit status for the script: 0 when the machine is ready, and 1 when it is not. At the end of --off it is
    always 0, because the user has just asked for the machine not to be ready.

    @param after_revert True when this is called at the end of --off. The closing words are then different. The ordinary
                        ones say that a measurement would not mean much and how to put that right, and after --off that
                        would read as though something had gone wrong.
    """
    ready, problems = describe_state()

    using = governors()
    distinct = sorted(set(using.values()))
    print(f"  governor    : {', '.join(distinct) if distinct else 'unknown'}, on {len(using)} processors")

    for state in idle_states(online_processors()[0] if online_processors() else 0):
        mark = "switched off" if state["disabled"] else "in use"
        print(f"  idle state  : {state['name']:<8} {mark:<12}  takes {time_to_wake(state['latency_us'])}")

    print()
    if ready:
        if after_revert:
            # The old settings are back, and the machine is still ready for measuring. So somebody had set it up that
            # way before --on was run, and the user is told, because they probably expect it to be saving electricity.
            print("The earlier settings are back, and this machine is still ready for measuring latency.")
            print("It was already set up that way before --on was run.")
            return 0
        print("This machine is ready for measuring latency.")
        return 0

    if after_revert:
        print("This machine is back to its earlier settings, which save electricity and keep the fans quieter.")
        print("It is not ready for measuring latency, which is as it should be after --off.")
        print()
        print("Before measuring again, run:  sudo python3 scripts/measurement_machine.py --on")
        return 0

    print("This machine is not ready for measuring latency. Figures taken now would be wrong, because:")
    for problem in problems:
        print(f"  - {problem}")
    print()
    print("To put it right, run:  sudo python3 scripts/measurement_machine.py --on")
    return 1


def parse_arguments() -> argparse.Namespace:
    """Reads the command line. The text at the top of this file is what --help prints."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--on", action="store_true", help="prepare the machine for measuring (needs root)")
    group.add_argument("--off", action="store_true", help="put the machine back as it was (needs root)")
    return parser.parse_args()


def main() -> int:
    """Does what the command line asks for: --on, --off, or, with neither, a report.

    Returns the exit status for the script. For a report and for --on it is 0 when the machine is ready for measuring and
    1 when it is not, so another script can test it. For --off it is 0 when the work was done.
    """
    arguments = parse_arguments()
    if arguments.on:
        return apply_measuring_state()
    if arguments.off:
        return restore_previous_state()
    return report_state()


if __name__ == "__main__":
    sys.exit(main())
