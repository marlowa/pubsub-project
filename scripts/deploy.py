#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
deploy.py — deploy a pubsub release artefact.

Steps (in order):
  1. Unpack the release .tar.gz into the install directory (if --artefact given).
  2. Expand ${placeholder} in etc/**/*.toml and in application.properties inside
     the admin-service JAR, using values from the env TOML.
     Placeholder names are the full flattened TOML path, e.g.
       [arbiter_primary] peer_host  →  ${arbiter_primary_peer_host}.
  3. Resolve the CPU core layout for this machine and write run/cpu_layout.toml.
     The env TOML declares which processes run on each host ([machines.*]) and
     the order in which they surrender a dedicated core (hot_path_rank); this
     step reads the host's real topology and turns that intent into core ids.
     Because deploy runs on the target machine, one declaration serves hosts of
     different sizes and survives a hardware refresh.
  4. Generate self-signed TLS certificates for each [tls.*] section in the env
     TOML, and the certificates of [operator_certificates]: a certificate
     authority for operators, a certificate it signs for each sequencer's
     listener for operators, and one operator's certificate (unless
     --skip-certs).
  5. Create or update the PostgreSQL database via db/create_db.py
     (unless --skip-db).
  6. Provision FIX client SCRAM credentials from [[fix_credentials]] entries in
     the env TOML.  Derives fresh SCRAM material from the configured plaintext
     password and writes it directly into the database, making this step the
     single authoritative source for those credentials.
  7. Export SCRAM credentials from the database to credentials.toml via
     db/export_credentials.py.
  8. If the environment runs the order activity recorder ([oar] enabled = true),
     create the topic it publishes to, if it is missing, and give the recorder
     permission to use it. The deployment stops with an error if the topic's
     settings could lose events or stop the recorder publishing. It needs an
     unpacked Kafka release, whose directory the environment variable
     PUBSUB_KAFKA_DIRECTORY names. Then register the schema of those events with
     the schema registry, save an export of the registry, and write the schema's
     number into the recorder's configuration (docs/pubsub/oar_external_stream.md,
     sections 8.2 and 10.5).

Usage:
  ./deploy.py [options]
"""

from __future__ import annotations
import argparse
import hashlib
import hmac
import ipaddress
import os
import re
import secrets
import shutil
import socket
import string
import subprocess
import sys
import tarfile
import zipfile
from dataclasses import dataclass
from pathlib import Path

import certificates
import cpu_layout
import development_kafka
import development_schema_registry
import environment_components
import environment_file
import kafka_administration
import schema_registry
import target_platform

# Matches intentional ${placeholder} patterns — used to catch unresolved
# placeholders after safe_substitute (which silently skips unknowns).
_PLACEHOLDER_RE = re.compile(r'\$\{([_a-zA-Z][_a-zA-Z0-9]*)\}')

_SCRIPT_DIR       = Path(__file__).resolve().parent
# The tree above scripts/. Sibling scripts are reached through _SCRIPT_DIR;
# everything the project owns -- environments/, db/, installed/ -- hangs off here.
_PROJECT_ROOT = _SCRIPT_DIR.parent
_DEFAULT_ENV_FILE = _PROJECT_ROOT / "environments" / "dev.toml"


# ── TOML helpers ──────────────────────────────────────────────────────────────



def load_env(path: Path) -> dict:
    """The settings of the environment whose file is at @p path, combined with the file it starts from."""
    return environment_file.read_environment(path).settings


def flatten_toml(data: dict, prefix: str = "") -> dict[str, str]:
    """Recursively flatten a parsed TOML dict into a {flattened_key: str_value} map.

    Nested sections are joined with underscores:
      [arbiter_primary] peer_host  →  arbiter_primary_peer_host
    Booleans are rendered as TOML literals ('true'/'false').
    Lists of scalars are rendered as a TOML array literal, so a value such as a
    histogram's bucket bounds can be declared once here and expanded into several
    component files that must agree on it. Lists of tables are skipped: a component
    file needs its own [[section]] headers, which no single substitution can produce.
    """
    result: dict[str, str] = {}
    for key, value in data.items():
        full_key = f"{prefix}_{key}" if prefix else key
        if isinstance(value, bool):
            result[full_key] = "true" if value else "false"
        elif isinstance(value, (str, int, float)):
            result[full_key] = str(value)
        elif isinstance(value, dict):
            result.update(flatten_toml(value, full_key))
        elif isinstance(value, list):
            if all(isinstance(item, (bool, int, float, str)) for item in value):
                result[full_key] = _render_toml_array(value)
    return result


def _render_toml_array(items: list) -> str:
    """Render a list of TOML scalars back into TOML array syntax.

    The result is substituted into a component .toml verbatim, so it has to be valid
    TOML on its own -- booleans lowercase, strings quoted, numbers bare.
    """
    rendered = []
    for item in items:
        if isinstance(item, bool):
            rendered.append("true" if item else "false")
        elif isinstance(item, str):
            rendered.append(f'"{item}"')
        else:
            rendered.append(str(item))
    return "[" + ", ".join(rendered) + "]"


# ── Artefact handling ─────────────────────────────────────────────────────────

def unpack_artefact(artefact_path: Path, install_dir: Path) -> None:
    """Unpack a release .tar.gz into install_dir, stripping the artefact's top-level directory."""
    install_dir.mkdir(parents=True, exist_ok=True)
    print(f"  {artefact_path.name}  →  {install_dir}")
    with tarfile.open(artefact_path, "r:gz") as tar:
        for member in tar.getmembers():
            # Strip the top-level directory (e.g. "pubsub-1.0-abc1234/").
            parts = member.name.split("/", 1)
            if len(parts) < 2 or not parts[1]:
                continue
            member.name = parts[1]
            try:
                tar.extract(member, path=install_dir)
            except OSError as exc:
                if exc.errno == 26:  # ETXTBSY — binary is running
                    target = install_dir / member.name
                    sys.exit(
                        f"\nerror: cannot overwrite running binary: {target}\n"
                        f"Stop the sandbox first:\n"
                        f"  python3 devenv.py stop\n"
                        f"Then re-run deploy."
                    )
                raise
    file_count = sum(1 for _ in install_dir.rglob("*") if _.is_file())
    print(f"  {file_count} file(s) installed")


# ── Drop copy ─────────────────────────────────────────────────────────────────

# The drop copy gateway's instances, each a section of the environment file and a component of its own.
DROP_COPY_GATEWAY_INSTANCES = ("drop_copy_gateway_a", "drop_copy_gateway_b")


def drop_copy_sessions_text(sessions: list[dict]) -> str:
    """The file of drop copy sessions the drop copy service reads at start, from the environment's [[drop_copy_session]]
    entries: a [[session]] table for each, with the comp id its client logs on with, and the firms and comp ids whose
    reports it receives (docs/venue/drop_copy.md, section 6.3).

    Each entry needs a comp_id, and a list of firms, a list of comp_ids, or both: the service refuses a session that
    would receive nothing, so the deployment stops here instead. An environment with no drop copy sessions gets a file
    that says so, "session = []", because the service refuses a file that does not say either way.
    """
    tables = ["# Written by scripts/deploy.py from the environment's [[drop_copy_session]] entries -- do not edit by hand."]
    for session in sessions:
        comp_id = session.get("comp_id", "")
        if not comp_id:
            sys.exit("error: a [[drop_copy_session]] entry has no comp_id")
        if not session.get("firms") and not session.get("comp_ids"):
            sys.exit(f"error: drop copy session {comp_id} names no firm and no comp id, so it would receive nothing")
        lines = ["[[session]]", f'comp_id  = "{comp_id}"']
        lines.append(f"firms    = {_render_toml_array(session.get('firms', []))}")
        lines.append(f"comp_ids = {_render_toml_array(session.get('comp_ids', []))}")
        tables.append("\n".join(lines))
    if not sessions:
        tables.append("# This environment has no drop copy sessions.\nsession = []")
    return "\n\n".join(tables) + "\n"


def drop_copy_sessions_file(install_dir: Path) -> Path:
    """The file of drop copy sessions this script writes and the drop copy service reads, named by [scope] sessions_file
    in its configuration."""
    return install_dir / "etc" / "drop_copy_gateway" / "drop_copy_sessions.toml"


def drop_copy_namespace(env: dict, install_dir: Path) -> dict[str, str]:
    """The placeholders of the drop copy gateways' configurations that are not taken from the environment as they are,
    and the file of sessions, written.

    There are two instances, each with a section of its own in the environment file, [drop_copy_gateway_a] and
    [drop_copy_gateway_b]. Both read the one file of sessions, written from the environment's [[drop_copy_session]]
    entries. Each instance's directory of files of numbers is made absolute, from the install directory when it is
    relative, and created; the two must differ, because each instance keeps its own record of what it sent. An
    environment with neither section runs no drop copy gateway and gets nothing here.
    """
    instances = [name for name in DROP_COPY_GATEWAY_INSTANCES if name in env]
    if not instances:
        return {}
    namespace: dict[str, str] = {}
    directories: dict[Path, str] = {}
    for name in instances:
        directory = Path(env[name].get("numbering_directory", f"var/{name}"))
        if not directory.is_absolute():
            directory = install_dir / directory
        if directory in directories:
            sys.exit(f"error: [{name}] and [{directories[directory]}] name the same numbering_directory, {directory}; "
                     "each drop copy gateway instance keeps its own record of what it sent")
        directories[directory] = name
        directory.mkdir(parents=True, exist_ok=True)
        namespace[f"{name}_numbering_directory"] = str(directory)
    sessions_file = drop_copy_sessions_file(install_dir)
    sessions_file.parent.mkdir(parents=True, exist_ok=True)
    sessions_file.write_text(drop_copy_sessions_text(env.get("drop_copy_session", [])), encoding="utf-8")
    namespace["drop_copy_gateway_sessions_file"] = str(sessions_file)
    return namespace


# ── Order activity recorder ───────────────────────────────────────────────────

def recorder_namespace(env: dict, install_dir: Path) -> dict[str, str]:
    """The placeholders of the order activity recorder's configuration that are not taken from the environment as they are: the files
    of trusted certificates, made absolute, because the recorder does not run in the install directory."""
    kafka = env.get("oar", {}).get("kafka", {})
    return {f"{prefix}_trusted_certificates_file": str(install_dir / section["trusted_certificates_file"])
            for prefix, section in (("oar_kafka", kafka), ("oar_kafka_registry", kafka.get("registry", {}))) if "trusted_certificates_file" in section}


def recorder_backlog_namespace(env: dict) -> dict[str, str]:
    """The placeholders of the matching engine publisher's [recorder_backlog] section (docs/pubsub/oar_external_stream.md, section 13.2).

    The publisher measures how far behind the order activity recorder is only in an environment that runs the recorder, which is one whose
    [oar] section says enabled = true. Such an environment must also say how long an execution report may wait for the recorder before the
    publisher reports it at Critical, as [oar] backlog_alarm_after, because the right time depends on the machines and is measured on them.
    An environment that does not run the recorder needs no such setting, and its publishers are given an age they never read.
    Exits with an error if the recorder runs and the setting is missing or is not a string such as "120s".
    """
    oar = env.get("oar", {})
    if not oar.get("enabled", False):
        return {"recorder_backlog_enabled": "false", "recorder_backlog_alarm_after": "120s"}
    alarm_after = oar.get("backlog_alarm_after")
    if not isinstance(alarm_after, str) or not alarm_after:
        sys.exit("error: [oar] enabled is true, so [oar] backlog_alarm_after must say how long an execution report may wait for the order "
                 "activity recorder before the matching engine publisher reports it at Critical, as a string such as \"120s\" "
                 "(docs/pubsub/oar_external_stream.md, section 13.2)")
    return {"recorder_backlog_enabled": "true", "recorder_backlog_alarm_after": alarm_after}


def recorder_end_of_day_namespace(env: dict) -> dict[str, str]:
    """The placeholder of how long the leading order activity recorder goes on after the end-of-day end, for the external messaging
    system to confirm every event of the day, before it reports the day's external record incomplete at Critical and stops
    (docs/pubsub/oar_external_stream.md, section 13.6).

    An environment that runs the recorder, one whose [oar] section says enabled = true, must say how long, as [oar] end_of_day_wait,
    because the right time depends on how fast the environment's external messaging system confirms what it is given. The end of the
    day never waits for the recorder, so this decides only how complete the day's external record is when the recorder stops. An
    environment that does not run the recorder needs no such setting, and its recorder configuration is given a time nothing reads.
    Exits with an error if the recorder runs and the setting is missing or is not a string such as "60s".
    """
    oar = env.get("oar", {})
    if not oar.get("enabled", False):
        return {"recorder_end_of_day_wait": "60s"}
    wait = oar.get("end_of_day_wait")
    if not isinstance(wait, str) or not wait:
        sys.exit("error: [oar] enabled is true, so [oar] end_of_day_wait must say how long the leading order activity recorder goes on after "
                 "the end of the day, for the external messaging system to confirm the day's last events, as a string such as \"60s\" "
                 "(docs/pubsub/oar_external_stream.md, section 13.6)")
    return {"recorder_end_of_day_wait": wait}


def set_up_kafka(env: dict, install_dir: Path, renew_certificates: bool) -> None:
    """Sets up the topics that the environment's programs publish to (docs/pubsub/oar_external_stream.md, section 10.5), and registers the
    schemas of what they publish (section 8.2). In an environment that runs a Kafka and a schema registry of its own, they are first made
    ready, and run only for as long as this takes unless they were running already."""
    print("=== setting up Kafka ===")
    if not env.get("oar", {}).get("enabled", False):
        print("  [oar] enabled is not true in the environment file, so the order activity recorder is not run — skipping\n")
        return
    try:
        if "kafka_server" in env:
            development_kafka.prepare(env, install_dir, renew_certificates)
        with development_kafka.running(env, install_dir, install_dir / "run"):
            kafka_administration.set_up_topics(env, install_dir)
            # After the topics, because a deployment that refuses a topic must not have registered anything.
            if "schema_registry" in env:
                development_schema_registry.prepare(env, install_dir)
            with development_schema_registry.running(env, install_dir, install_dir / "run"):
                schema_registry.register_schemas(env, install_dir)
    except kafka_administration.KafkaError as error:
        sys.exit(f"error: {error}")
    print()


# ── Template expansion ────────────────────────────────────────────────────────

def map_config_files_to_components(env: dict, install_dir: Path) -> dict[Path, str]:
    """Map each component's config file to the component key that owns it.

    The mapping is already declared, one to one, by components.<key>.config; this
    just inverts it.  It exists so a component can be told its own name during
    template expansion, which is what lets it find its entry in the machine-wide
    CPU layout file.  The name has to be the instance ("sequencer_secondary"),
    not the binary, because a primary and its secondary run the same binary and
    are ranked and placed separately.
    """
    owners: dict[Path, str] = {}
    for name, component in env.get("components", {}).items():
        config = component.get("config")
        if config is None:
            continue
        owners[(install_dir / config).resolve()] = name
    return owners


def remove_configurations_left_out(install_dir: Path, configurations: list[str]) -> None:
    """Removes the configurations of the programs that the environment leaves out. A release holds every program's, and one that the
    environment does not have has no settings to fill its configuration in with."""
    for configuration in configurations:
        (install_dir / configuration).unlink(missing_ok=True)


def expand_templates(install_dir: Path, namespace: dict[str, str], config_owners: dict[Path, str] | None = None) -> None:
    """Expand ${placeholder} in all .toml files under install_dir/etc/.

    Most placeholders come from the shared namespace and mean the same thing in
    every file.  ${component_name} is the exception: it resolves per file, to the
    component that declared that file as its config.
    """
    etc_dir = install_dir / "etc"
    if not etc_dir.is_dir():
        print(f"  warning: {etc_dir} not found — no templates to expand")
        return

    owners = config_owners or {}
    expanded = 0
    seen = 0
    for toml_path in sorted(etc_dir.rglob("*.toml")):
        seen += 1
        text = toml_path.read_text(encoding="utf-8")
        # A config file with no owner is one no component in *this* environment
        # declares as its config -- the release artefact ships the templates for
        # every environment, so dev installs prod's matching_engine.toml and
        # never launches it.  Such a file gets an empty component name rather
        # than an error: it has no component identity here, and saying so
        # honestly means that if it were ever launched, CpuLayout would fail at
        # startup with "no CPU layout component name configured" rather than
        # silently matching the wrong entry.
        file_namespace = {**namespace, "component_name": owners.get(toml_path.resolve(), "")}
        # safe_substitute leaves unrecognised $ sequences (e.g. bcrypt hashes
        # containing $2a$12$…) intact instead of raising ValueError.  We then
        # scan the result for any remaining ${identifier} patterns to catch
        # typos or genuinely missing namespace entries.
        result = string.Template(text).safe_substitute(file_namespace)
        unresolved = _PLACEHOLDER_RE.findall(result)
        if unresolved:
            sys.exit(f"error: undefined placeholder(s) {unresolved} in {toml_path.relative_to(install_dir)}")
        if result != text:
            toml_path.write_text(result, encoding="utf-8")
            expanded += 1
    where = etc_dir.relative_to(install_dir.parent)
    if expanded:
        print(f"  {expanded} of {seen} template(s) expanded in {where}/")
    elif seen:
        # Nothing to expand is a legitimate outcome and it used to look exactly like a successful
        # deployment: "0 template(s) expanded", exit zero, no other difference. It was read as
        # success twice in one session. Saying which of the two happened costs a line.
        #
        # Reaching here means the deployed configs held no placeholders, so they were expanded by
        # an earlier run. Deploying an artefact always unpacks fresh templates and expands them,
        # so this is the in-place path -- and if the caller was expecting a change to take effect,
        # that is the thing to say. See docs/bug_list.md, BUG-0015.
        print(f"  0 of {seen} template(s) expanded in {where}/ -- they were already expanded by an "
              f"earlier deployment, so nothing in them changed.")
        print("  If you expected an edit to take effect, deploy a release built since that edit: "
              "scripts/devsetup.sh, or deploy.py --artefact.")
    else:
        print(f"  no templates found in {where}/ -- nothing was deployed here")


# ── JAR property patching ─────────────────────────────────────────────────────

def patch_jar_properties(env: dict, install_dir: Path, namespace: dict[str, str]) -> None:
    """Expand ${placeholder} in application.properties inside the admin-service JAR."""
    comp = env.get("components", {}).get("admin_service")
    if comp is None or "jar" not in comp:
        print("  no admin_service jar — skipping")
        return

    jar_path = (install_dir / comp["jar"]).resolve()
    if not jar_path.is_file():
        print(f"  warning: {jar_path.name} not found — skipping JAR properties patch")
        return

    prop_entry = "application.properties"
    with zipfile.ZipFile(jar_path, "r") as zf:
        if prop_entry not in zf.namelist():
            sys.exit(f"error: {prop_entry} not found in {jar_path.name}")
        original_text = zf.read(prop_entry).decode("utf-8")

    result = string.Template(original_text).safe_substitute(namespace)
    unresolved = _PLACEHOLDER_RE.findall(result)
    if unresolved:
        sys.exit(f"error: undefined placeholder(s) {unresolved} in {prop_entry}")

    if result == original_text:
        print(f"  {prop_entry}: no placeholders to expand")
        return

    tmp_path = jar_path.with_suffix(".jar.tmp")
    try:
        with zipfile.ZipFile(jar_path, "r") as zin, \
             zipfile.ZipFile(tmp_path, "w") as zout:
            for item in zin.infolist():
                data = result.encode("utf-8") if item.filename == prop_entry else zin.read(item)
                zout.writestr(item, data)
        shutil.move(str(tmp_path), str(jar_path))
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink()
        raise
    print(f"  patched: {prop_entry} in {jar_path.name}")


# ── TLS certificate generation ────────────────────────────────────────────────

def _generate_self_signed_cert(cert_path: Path, key_path: Path) -> None:
    subprocess.run(
        [
            "openssl", "req", "-x509",
            "-newkey", "rsa:2048", "-nodes",
            "-keyout", str(key_path),
            "-out",    str(cert_path),
            "-days",   "3650",
            "-subj",   "/CN=localhost",
        ],
        check=True,
        capture_output=True,
    )


def provide_identifier_secrets(install_dir: Path, namespace: dict) -> None:
    """Makes sure the file holding each matching engine's identifier secret exists, writing a new one where none does.

    The secret is 32 random bytes, written as 64 hexadecimal digits, readable by the owner alone. The keys of the
    engine's OrderID and ExecID values are derived from it (docs/availability/deterministic_matching_engine.md,
    section 3.3). Both engines of a pair must hold the same secret. In an environment whose two engines name the same
    file on one machine they share it; for a pair on two machines the operator copies the one file to both, and the
    engines bar each other from leading if their secrets differ. An existing file is never replaced, because the
    identifiers a member was given today could then no longer be turned back into their positions in the WAL. A
    relative path is taken from the install directory, and the expanded configuration is given the absolute path."""
    for key in ("matching_engine_identifier_secret_file", "matching_engine_secondary_identifier_secret_file"):
        if key not in namespace:
            continue
        configured = Path(namespace[key])
        secret_path = configured if configured.is_absolute() else install_dir / configured
        if not secret_path.exists():
            secret_path.parent.mkdir(parents=True, exist_ok=True)
            descriptor = os.open(secret_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(descriptor, "w") as secret_file:
                secret_file.write(secrets.token_hex(32) + "\n")
            print(f"wrote a new identifier secret to {secret_path}")
        namespace[key] = str(secret_path)


def generate_tls_certs(env: dict, install_dir: Path, force: bool) -> None:
    """Generate a self-signed cert/key pair for each unique [tls.*] endpoint."""
    tls_sections = env.get("tls", {})
    if not tls_sections:
        print("  no [tls.*] sections in env TOML — skipping")
        return

    seen: set[tuple[Path, Path]] = set()
    for tls_name, tls_conf in tls_sections.items():
        cert_name = tls_conf.get("cert", "")
        key_name  = tls_conf.get("key", "")
        if not cert_name or not key_name:
            continue

        comp = env.get("components", {}).get(tls_name)
        if comp is None:
            print(f"  warning: no component '{tls_name}' for [tls.{tls_name}] — skipping")
            continue

        workdir   = (install_dir / comp["workdir"]).resolve()
        cert_path = workdir / cert_name
        key_path  = workdir / key_name

        pair = (cert_path, key_path)
        if pair in seen:
            continue
        seen.add(pair)

        if not force and cert_path.exists() and key_path.exists():
            print(f"  {cert_name}: already exists — skipping (use --force-certs to regenerate)")
            continue

        workdir.mkdir(parents=True, exist_ok=True)
        _generate_self_signed_cert(cert_path, key_path)
        print(f"  generated: {cert_path.relative_to(install_dir)}")

    _generate_fix_client_truststore(env, install_dir, force)


def generate_operator_certificates(env: dict, install_dir: Path, force: bool) -> None:
    """Make the certificates an operator halts trading, or lifts a halt, with (docs/availability/voided_commands.md, 6.2).

    [operator_certificates] names a directory, relative to the install directory, for a certificate authority and for
    one operator's certificate signed by it, which scripts/operator_halt.py presents. Each component it lists as a
    listener, a sequencer, is given a certificate for its listener for operators, signed by the same authority and
    naming the listener's host, and a copy of the authority's certificate, in its working directory under the names
    its own section gives (operator_tls_certificate, operator_tls_private_key and operator_tls_ca). A sequencer accepts
    only a client whose certificate the authority signed, and the tool accepts only a sequencer whose certificate it
    signed. Nothing that exists is replaced, unless force is given; a new authority replaces every certificate it signs.

    Each authentication service listed in authentication_services is given a certificate for its listener for
    administration, signed by the same authority, and a copy of the authority's certificate, under the names its own
    section gives (admin_tls_certificate, admin_tls_private_key and admin_tls_ca). Whoever connects there can set any
    member's password, so the service accepts only a client whose certificate the authority signed, and the
    administration service, which presents the operator's certificate, accepts only a service whose certificate the
    authority signed and names the host it connects to (BUG-0343). That host is the one [admin_service] gives:
    auth_service_host for auth_service_a, and auth_service_secondary_host for auth_service_b.
    """
    settings = env.get("operator_certificates")
    if not settings:
        print("  no [operator_certificates] section in env TOML — skipping")
        return
    directory = install_dir / settings["directory"]
    directory.mkdir(parents=True, exist_ok=True)
    authority_certificate = directory / "operator_ca.crt"
    authority_key = directory / "operator_ca.key"
    renew_every_certificate = force or not authority_certificate.exists() or not authority_key.exists()
    if renew_every_certificate:
        certificates.generate_certificate_authority(authority_certificate, authority_key, "pubsub operator certificate authority")
        print(f"  generated: {authority_certificate.relative_to(install_dir)}")
    else:
        print(f"  {authority_certificate.relative_to(install_dir)}: already exists — skipping (use --force-certs to regenerate)")

    operator_certificate = directory / "operator.crt"
    operator_key = directory / "operator.key"
    if renew_every_certificate or not operator_certificate.exists() or not operator_key.exists():
        certificates.generate_signed_certificate(operator_certificate, operator_key, settings["operator_name"],
                                                 ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment",
                                                  "extendedKeyUsage=clientAuth"],
                                                 authority_certificate, authority_key=authority_key)
        print(f"  generated: {operator_certificate.relative_to(install_dir)} (operator {settings['operator_name']})")

    signer = _OperatorAuthority(authority_certificate, authority_key, renew_every_certificate, install_dir)
    for listener in settings.get("listeners", []):
        component = env.get("components", {}).get(listener)
        listener_settings = env.get(listener)
        if component is None or listener_settings is None:
            print(f"  warning: no component or section '{listener}' for [operator_certificates] — skipping")
            continue
        files = ListenerFiles(listener_settings["operator_tls_certificate"], listener_settings["operator_tls_private_key"],
                              listener_settings["operator_tls_ca"])
        signer.give_listener_a_certificate((install_dir / component["workdir"]).resolve(), files, listener_settings["operator_listen_host"],
                                           f"{listener} listener for operators")

    host_keys = {"auth_service_a": "auth_service_host", "auth_service_b": "auth_service_secondary_host"}
    for service in settings.get("authentication_services", []):
        component = env.get("components", {}).get(service)
        service_settings = env.get(service)
        host = env.get("admin_service", {}).get(host_keys.get(service, ""), "")
        if component is None or service_settings is None or not host:
            print(f"  warning: no component, section or [admin_service] host for '{service}' in [operator_certificates] — skipping")
            continue
        files = ListenerFiles(service_settings["admin_tls_certificate"], service_settings["admin_tls_private_key"], service_settings["admin_tls_ca"])
        signer.give_listener_a_certificate((install_dir / component["workdir"]).resolve(), files, host, f"{service} listener for administration")


@dataclass(frozen=True)
class ListenerFiles:
    """The names, in a listener's working directory, of its certificate, its private key and the copy of the authority's
    certificate it checks its clients' certificates with."""
    certificate: str
    private_key: str
    authority: str


class _OperatorAuthority:
    """The operator's certificate authority, signing the certificates of the listeners that accept the operator."""

    def __init__(self, certificate: Path, key: Path, renew_every_certificate: bool, install_dir: Path) -> None:
        self.certificate = certificate
        self.key = key
        self.renew_every_certificate = renew_every_certificate
        self.install_dir = install_dir

    def give_listener_a_certificate(self, workdir: Path, files: ListenerFiles, host: str, description: str) -> None:
        """Puts a copy of the authority's certificate in workdir under the name files gives, and a certificate for a
        listener reached at host, signed by the authority, with its key, unless they exist and nothing is to be renewed.
        The certificate names host, localhost and 127.0.0.1, because each client checks that it names the host it
        connected to; a listener on every interface is reached by this machine's fully qualified name."""
        workdir.mkdir(parents=True, exist_ok=True)
        certificate = workdir / files.certificate
        key = workdir / files.private_key
        # The copy is made every time, so that the listener always trusts the authority in the directory.
        shutil.copy2(self.certificate, workdir / files.authority)
        if not self.renew_every_certificate and certificate.exists() and key.exists():
            print(f"  {certificate.relative_to(self.install_dir)}: already exists — skipping (use --force-certs to regenerate)")
            return
        names = ["DNS:localhost", "IP:127.0.0.1"]
        try:
            address = ipaddress.ip_address(host)
            names.append(f"DNS:{socket.getfqdn()}" if address.is_unspecified else f"IP:{host}")
        except ValueError:
            names.append(f"DNS:{host}")
        certificates.generate_signed_certificate(certificate, key, description,
                                                 ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment",
                                                  "extendedKeyUsage=serverAuth", "subjectAltName=" + ",".join(dict.fromkeys(names))],
                                                 self.certificate, authority_key=self.key)
        print(f"  generated: {certificate.relative_to(self.install_dir)}")


def _generate_fix_client_truststore(env: dict, install_dir: Path, force: bool) -> None:
    """Import a FIX gateway's TLS cert into a JKS truststore for fix-test-client.

    Takes the first gateway instance that has a [tls.*] section. The instances share a
    certificate today, so the client trusts whichever it connects to; if they are ever
    given distinct certs, every one of them needs importing into the same truststore.
    """
    gateway_name = next((name for name in env.get("tls", {}) if name.startswith("fix_order_gateway")), None)
    if gateway_name is None:
        return
    gateway_tls = env["tls"][gateway_name]

    gateway_comp = env.get("components", {}).get(gateway_name)
    client_comp  = env.get("components", {}).get("fix_test_client")
    if gateway_comp is None or client_comp is None:
        return

    cert_path = (install_dir / gateway_comp["workdir"]).resolve() / gateway_tls.get("cert", "")
    if not cert_path.exists():
        return

    jks_dir  = (install_dir / client_comp["workdir"]).resolve() / "config"
    jks_path = jks_dir / "fix_gateway_trust.jks"

    if not force and jks_path.exists():
        print("  fix_gateway_trust.jks: already exists — skipping (use --force-certs to regenerate)")
        return

    jks_dir.mkdir(parents=True, exist_ok=True)
    if jks_path.exists():
        jks_path.unlink()

    subprocess.run(
        [
            "keytool", "-importcert", "-trustcacerts", "-noprompt",
            "-file",      str(cert_path),
            "-keystore",  str(jks_path),
            "-storepass", "pubsub_dev",
            "-alias",     "fix_gateway",
        ],
        check=True,
        capture_output=True,
    )
    print(f"  generated: {jks_path.relative_to(install_dir)}")


# ── FIX credential provisioning ───────────────────────────────────────────────

def _derive_scram(password: str, iterations: int = 4096) -> dict:
    """Derive SCRAM-SHA-256 material from a plaintext password.

    Returns a dict with stored_key, server_key, salt (all hex strings) and
    iterations.  A fresh random salt is generated on each call so the output
    changes every deploy; that is intentional -- the auth service is the source
    of truth and always receives authoritative values from this step.
    """
    salt = secrets.token_bytes(16)
    salted = hashlib.pbkdf2_hmac('sha256', password.encode('utf-8'), salt, iterations, dklen=32)
    client_key = hmac.new(salted, b'Client Key', hashlib.sha256).digest()
    stored_key = hashlib.sha256(client_key).hexdigest()
    server_key = hmac.new(salted, b'Server Key', hashlib.sha256).digest().hex()
    return {
        'stored_key': stored_key,
        'server_key': server_key,
        'salt':       salt.hex(),
        'iterations': iterations,
    }


def provision_fix_credentials(env: dict) -> None:
    """Provision FIX client SCRAM credentials from [[fix_credentials]] in the env TOML.

    For each entry, derives fresh SCRAM material from the plaintext password and
    writes it to the database.  The subsequent export_credentials.py step will
    then export correct values regardless of what was in the database before.

    This step is the single authoritative source for FIX client credentials: the
    plaintext password lives in the env TOML and the database always reflects it
    after a deploy.
    """
    entries = env.get("fix_credentials", [])
    if not entries:
        print("  no [[fix_credentials]] entries -- skipping")
        return

    db       = env["db"]
    host     = db["host"]
    port     = db["port"]
    name     = db["name"]
    user     = db["user"]
    prefix   = db.get("table_prefix", "pubsub_")
    app_pass = os.environ.get("PUBSUB_APP_DB_PASSWORD", "pubsub_dev")

    for entry in entries:
        comp_id  = entry.get("comp_id", "")
        password = entry.get("password", "")
        if not comp_id or not password:
            sys.exit("error: [[fix_credentials]] entry is missing comp_id or password")

        scram = _derive_scram(password)
        sql = (
            f"UPDATE {prefix}comp_id "
            f"SET stored_key='{scram['stored_key']}', "
            f"    server_key='{scram['server_key']}', "
            f"    salt='{scram['salt']}', "
            f"    iterations={scram['iterations']} "
            f"WHERE comp_id='{comp_id}';"
        )
        result = subprocess.run(
            ["psql", "--host", host, "--port", str(port),
             "--username", user, "--dbname", name,
             "--command", sql],
            capture_output=True, text=True, check=False,
            env={**os.environ, "PGPASSWORD": app_pass},
        )
        if result.returncode != 0:
            sys.exit(
                f"error: failed to provision credential for '{comp_id}':\n"
                f"  {result.stderr.strip()}"
            )
        if "UPDATE 0" in result.stdout:
            sys.exit(
                f"error: no row found for comp_id='{comp_id}' -- "
                f"create the comp_id via the admin service before deploying"
            )
        print(f"  provisioned: {comp_id}")


# ── CPU core layout ───────────────────────────────────────────────────────────

# Reactor thread plus the one ApplicationThread every component registers.
# Used only when the binary cannot be asked; see query_hot_path_thread_count().
_ASSUMED_HOT_PATH_THREAD_COUNT = 2


def query_hot_path_thread_count(install_dir: Path, component: dict) -> tuple[int, bool]:
    """Ask a component's binary how many hot-path threads it will register.

    The application knows how many threads it registers with the Reactor and the
    environment TOML must not need to know: a count in configuration is a second
    source of truth that drifts the moment someone adds a thread, and drifts
    silently.  deploy.py runs on the target host, so the binary is present and
    can be asked.

    Falls back to the framework invariant -- reactor thread plus the one
    ApplicationThread every component registers -- when the binary is absent or
    does not support the query, so a deploy from a partial tree still produces a
    layout.  Returns (count, queried) so the caller can report the fallback: an
    assumed count is correct today and would be wrong the moment a component
    registers a second ApplicationThread, which is exactly the drift the query
    exists to prevent.
    """
    binary = component.get("binary")
    if binary is None:
        return _ASSUMED_HOT_PATH_THREAD_COUNT, False

    binary_path = install_dir / binary
    if not binary_path.is_file():
        return _ASSUMED_HOT_PATH_THREAD_COUNT, False

    # The installed binaries do not carry an RPATH, so they cannot find
    # libpubsub_itc_fw.so on their own.  devenv.py prepends the install lib
    # directories when it launches a component and this must do the same, or
    # every query fails with a loader error and the layout is silently computed
    # from assumed counts.  GNUInstallDirs uses lib64 on RHEL8; include both
    # rather than probing which one CMake chose.
    library_dirs = [str(d) for d in (install_dir / "lib64", install_dir / "lib") if d.is_dir()]
    child_env = os.environ.copy()
    existing = child_env.get("LD_LIBRARY_PATH", "")
    child_env["LD_LIBRARY_PATH"] = ":".join(library_dirs + ([existing] if existing else []))

    try:
        result = subprocess.run(
            [str(binary_path), "--hot-path-thread-count"],
            capture_output=True, text=True, timeout=10, check=False, env=child_env,
        )
    except (OSError, subprocess.SubprocessError):
        return _ASSUMED_HOT_PATH_THREAD_COUNT, False

    if result.returncode != 0:
        return _ASSUMED_HOT_PATH_THREAD_COUNT, False
    try:
        return int(result.stdout.strip()), True
    except ValueError:
        return _ASSUMED_HOT_PATH_THREAD_COUNT, False


def resolve_cpu_layout(env: dict, install_dir: Path, run_dir: Path, no_ha: bool = False) -> Path | None:
    """Resolve declared hot_path_rank values into core ids for this machine.

    Writes one machine-wide layout file into run/ and reports the result.  The
    report is not decoration: whether a demoted rank group is correct depends on
    the machine, and nothing in the layout can tell a functional-test VM from a
    production host.  A demotion visible here is diagnosable; one visible only as
    unexplained latency is not.
    """
    machines = env.get("machines")
    if not machines:
        print("  no [machines.*] in the env TOML -- no layout computed")
        return None

    try:
        machine_key, machine = cpu_layout.select_machine(machines)
    except cpu_layout.LayoutError as exc:
        sys.exit(f"error: {exc}")

    components = env.get("components", {})
    # A component the environment does not run, such as the order activity recorder while it is switched off, takes no core.
    on_machine = [name for name in machine.get("components", []) if name not in components or environment_components.is_switched_on(env, name)]

    # Without high availability the layout is computed over the reduced set, not
    # over everything with the absentees skipped at start-up.  Skipping at
    # start-up leaves their cores reserved and idle, which is the wrong trade on a
    # machine running the whole venue: the point of turning high availability off
    # there is to stop imitating a deployment of one process per machine, so the
    # components that do run should have the cores the others are not using.
    #
    # Second instances go with the secondaries.  A "_b" instance is not a high
    # availability partner -- it is another instance of the same role -- but it
    # exists for the same reason the secondaries do, and on one machine it is the
    # same imitation.  Leaving it out is part of the same decision.
    #
    # The cost is that a layout computed this way cannot be compared against one
    # computed the other way: the same component gets different cores. That is why
    # it is a deploy-time choice a person makes, and not the default.
    if no_ha:
        excluded = [
            name for name in on_machine
            if components.get(name, {}).get("ha_only", False) or name.endswith("_b")
        ]
        if excluded:
            print(
                f"  --no-ha   : leaving {len(excluded)} component(s) out of the layout: "
                f"{', '.join(sorted(excluded))}"
            )
            on_machine = [name for name in on_machine if name not in set(excluded)]

    unknown = [name for name in on_machine if name not in components]
    if unknown:
        sys.exit(
            f"error: [machines.\"{machine_key}\"] lists component(s) with no "
            f"[components.*] entry: {', '.join(unknown)}"
        )

    ranks = {
        name: components[name]["hot_path_rank"]
        for name in on_machine
        if "hot_path_rank" in components[name]
    }
    thread_counts: dict[str, int] = {}
    assumed: list[str] = []
    for name in ranks:
        count, queried = query_hot_path_thread_count(install_dir, components[name])
        thread_counts[name] = count
        if not queried:
            assumed.append(name)
    if assumed:
        print(
            f"  note: {len(assumed)} binaries could not be asked for their hot-path thread count;\n"
            f"        assuming {_ASSUMED_HOT_PATH_THREAD_COUNT} each (reactor thread + one "
            f"ApplicationThread):\n"
            f"        {', '.join(sorted(assumed))}"
        )
        print()

    # reserve_cpu0 is a framework-wide setting in [shared], not a per-machine one:
    # it says cpu0 belongs to the OS, which is true of every host or none.
    reserve_cpu0 = bool(env.get("shared", {}).get("reactor_cpu_pinning_reserve_cpu0", True))

    try:
        layout = cpu_layout.resolve_layout(
            machine=machine_key,
            components_on_machine=on_machine,
            ranks=ranks,
            thread_counts=thread_counts,
            topology=cpu_layout.read_topology(),
            minimum_background_cores=machine.get("minimum_background_cores", 0),
            reserve_cpu0=reserve_cpu0,
            # Only the C++ components have a Quill backend to place; the JVMs
            # are declared with "jar" rather than "binary" and have none.
            quill_backend_components=[name for name in on_machine if "binary" in components[name]],
        )
    except (cpu_layout.LayoutError, RuntimeError) as exc:
        sys.exit(f"error: {exc}")

    print(cpu_layout.format_layout(layout))

    layout_path = run_dir / "cpu_layout.toml"
    layout_path.write_text(cpu_layout.render_layout_file(layout), encoding="utf-8")

    # The wrapper closes the two holes a C++ self-mask cannot: the window before
    # main() is entered, and the JVM components, which have no main() of ours.
    wrapper_path = run_dir / "background_tier"
    wrapper_path.write_text(cpu_layout.render_background_wrapper(layout), encoding="utf-8")
    wrapper_path.chmod(0o755)

    print()
    print(f"  wrote {layout_path}")
    print(f"  wrote {wrapper_path}")
    return layout_path


# ── Database setup ────────────────────────────────────────────────────────────

def run_create_db(
    env: dict,
    drop_existing: bool,
    sudo_postgres: bool,
    liquibase_contexts: str,
) -> None:
    """Runs db/create_db.py for the environment's database, dropping it first if asked, and then liquibase with the
    contexts given; stops the deployment if either fails."""
    db      = env["db"]
    script  = _PROJECT_ROOT / "db" / "create_db.py"
    command = [
        sys.executable, str(script),
        "--db-name",  db["name"],
        "--app-user", db["user"],
        "--pg-host",  db["host"],
        "--pg-port",  str(db["port"]),
    ]
    if drop_existing:
        command.append("--drop-existing")
    if sudo_postgres:
        command.append("--sudo-postgres")
    if liquibase_contexts:
        command.extend(["--contexts", liquibase_contexts])

    result = subprocess.run(command, check=False)
    if result.returncode != 0:
        sys.exit(
            f"error: create_db.py exited with code {result.returncode}\n"
            "  hint: if the database already exists and is up to date, re-run with --skip-db"
        )


def override_db_port(env: dict, port: int) -> None:
    """Replace the environment file's PostgreSQL port, in both places that carry it.

    @param[in,out] env  Parsed environment, modified in place.
    @param[in] port     Port to use instead of the one the file names.

    Applied to the parsed environment rather than passed down the call chain, so that
    everything downstream sees one consistent value: create_db.py, export_credentials.py, the
    ${db_port} placeholder in any component template, and the JDBC URL baked into the admin
    service's properties. Overriding only the psql calls would leave the Java service pointed
    at a port with nothing on it, which is a worse failure than not being able to override at
    all -- it deploys clean and fails later.
    """
    env["db"]["port"] = port
    admin = env.get("admin_service", {})
    url = admin.get("db_url", "")
    if url:
        admin["db_url"] = re.sub(r"(jdbc:postgresql://[^:/]+:)\d+", rf"\g<1>{port}", url)


def check_admin_service_db_url(env: dict) -> None:
    """Fail when [admin_service] db_url disagrees with the [db] section.

    Two keys name one database: the Python tooling connects with [db], the Java admin service
    with a JDBC URL that repeats the same host, port and name. A comment in each environment
    file was the only thing holding them together, and a host whose cluster is not on 5432 has
    to change both -- so the failure mode is a deploy that succeeds while the admin service
    alone cannot connect, reported as a refused connection nobody traces back to this file.
    """
    url = env.get("admin_service", {}).get("db_url", "")
    if not url:
        return
    match = re.match(r"jdbc:postgresql://([^:/]+):(\d+)/([^?]+)", url)
    if match is None:
        sys.exit(f"error: [admin_service] db_url is not jdbc:postgresql://host:port/name: {url}")

    db = env["db"]
    expected = (str(db["host"]), str(db["port"]), str(db["name"]))
    if match.groups() != expected:
        sys.exit(
            f"error: [admin_service] db_url disagrees with the [db] section\n"
            f"  db_url : {match.group(1)}:{match.group(2)}/{match.group(3)}\n"
            f"  [db]   : {expected[0]}:{expected[1]}/{expected[2]}\n"
            f"  both name the same database; change them together"
        )


def run_export_credentials(env: dict, install_dir: Path) -> None:
    """Runs db/export_credentials.py to write the authentication service's credentials and the sequencers' file of firms'
    shares into the install directory; stops the deployment if it fails."""
    db         = env["db"]
    script     = _PROJECT_ROOT / "db" / "export_credentials.py"
    creds_file = install_dir / "etc" / "authentication_service" / "credentials.toml"

    result = subprocess.run([
        sys.executable, str(script),
        "--credentials-file", str(creds_file),
        # Each firm's share of the record of command identifiers, for the leading sequencer
        # (docs/availability/the_record_of_commands_never_stops_trading.md, section 5).
        "--firm-shares-file", str(install_dir / "etc" / "sequencer" / "firm_shares.toml"),
        "--db-host",          db["host"],
        "--db-port",          str(db["port"]),
        "--db-name",          db["name"],
        "--db-user",          db["user"],
    ], check=False)
    if result.returncode != 0:
        sys.exit(f"error: export_credentials.py exited with code {result.returncode}")


# ── Entry point ───────────────────────────────────────────────────────────────

def parse_args() -> argparse.Namespace:
    """The command line, as parsed."""
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--artefact", type=Path, default=None, metavar="PATH",
        help="release .tar.gz to unpack into the install directory before deploying",
    )
    parser.add_argument(
        "--env", type=Path, default=_DEFAULT_ENV_FILE, metavar="PATH",
        help=f"environment TOML (default: {_DEFAULT_ENV_FILE})",
    )
    parser.add_argument(
        "--placeholder-environment", action="store_true",
        help="deploy an environment file whose [env] section says placeholder = true. Such a file is not a "
             "tested configuration (docs/bug_list.md, BUG-0073), so this has to be asked for",
    )
    parser.add_argument(
        "--install-dir", type=Path, default=None, metavar="PATH",
        help="install directory for binaries and config "
             "(default: paths.install_dir from the env TOML)",
    )
    parser.add_argument(
        "--skip-certs", action="store_true",
        help="skip TLS certificate generation",
    )
    parser.add_argument(
        "--force-certs", action="store_true",
        help="regenerate TLS certificates even if they already exist",
    )
    parser.add_argument(
        "--skip-db", action="store_true",
        help="skip database creation and credential export",
    )
    parser.add_argument(
        "--skip-create-db", action="store_true",
        help="skip database creation but still export credentials (use when the database already exists)",
    )
    parser.add_argument(
        "--drop-db", action="store_true",
        help="drop and recreate the database before applying Liquibase changesets (destructive)",
    )
    parser.add_argument(
        "--db-port", type=int, default=None, metavar="PORT",
        help="PostgreSQL port, overriding the [db] section of the environment file. For a host "
             "whose cluster is not on the port the environment file names -- an RHEL8 target host "
             "among them. The [admin_service] db_url is rewritten to match, so the Java "
             "service is deployed against the same database as everything else.",
    )
    parser.add_argument(
        "--sudo-postgres", action="store_true",
        help="prefix psql commands with 'sudo -u postgres' (passed to create_db.py)",
    )
    parser.add_argument(
        "--liquibase-contexts", default="", metavar="CONTEXTS",
        help="Liquibase context filter passed to create_db.py, e.g. 'production'",
    )
    parser.add_argument(
        "--no-ha", action="store_true",
        help="compute the CPU layout for a deployment without high availability: "
             "ha_only components and second instances are left out, so the components "
             "that do run get more cores each. devenv.py --no-ha then starts that set",
    )
    return parser.parse_args()


def publishers_started(env: dict) -> int:
    """How many matching engine publishers the environment starts: every component run from the publisher's binary,
    leaving out those marked ha_only when high availability is off."""
    ha_enabled = bool(env.get("ha", {}).get("enabled", False))
    return sum(1 for component in env.get("components", {}).values()
               if Path(str(component.get("binary", ""))).name == "matching_engine_publisher" and (ha_enabled or not component.get("ha_only", False)))


def technical_events_publishers(env: dict) -> dict[str, str]:
    """Where each matching engine publisher serves the technical_events topic, for the components that subscribe to it to
    learn of the end of the trading day (docs/venue/start_and_end_of_day.md, section 4.4, decision 10c).

    Returns the values technical_events_publisher_primary_host and _port, and the same for the secondary. A publisher the
    environment does not start, being absent or marked ha_only while high availability is off, is given an empty host
    and port 0, and the subscribers do not connect to it. A publisher is recognised by its binary, and its environment
    section is the one named after its configuration file, such as [matching_engine_publisher_primary].
    """
    ha_enabled = bool(env.get("ha", {}).get("enabled", False))
    values = {f"technical_events_publisher_{which}_{field}": ("" if field == "host" else "0")
              for which in ("primary", "secondary") for field in ("host", "port")}
    for component in env.get("components", {}).values():
        if Path(str(component.get("binary", ""))).name != "matching_engine_publisher":
            continue
        if component.get("ha_only", False) and not ha_enabled:
            continue
        section_name = Path(str(component.get("config", ""))).stem
        which = "primary" if section_name.endswith("_primary") else "secondary" if section_name.endswith("_secondary") else None
        section = env.get(section_name, {})
        if which is None or "topics_technical_events_listen_port" not in section:
            continue
        values[f"technical_events_publisher_{which}_host"] = str(section.get("network_listen_host", "127.0.0.1"))
        values[f"technical_events_publisher_{which}_port"] = str(section["topics_technical_events_listen_port"])
    return values


def sequencer_operator_listeners(env: dict, install_dir: Path) -> dict[str, str]:
    """Where each sequencer listens for operators, and the directory of the operator's certificates, for the
    administration service, which asks the sequencers to change a firm's share for the current trading day
    (docs/availability/the_record_of_commands_never_stops_trading.md, section 5.1).

    Returns sequencer_operator_primary_host and _port, the same for the secondary, and operator_certificates_directory.
    A sequencer the environment has no section for, or whose section names no listener, is given an empty host and port
    0, and the service does not ask it; with no [operator_certificates] the directory is empty, and the service does
    not offer the change for today. A listener on every interface is reached at this machine's fully qualified name,
    which the listener's certificate names, as operator_requests.py reaches it.
    """
    values = {}
    for which in ("primary", "secondary"):
        section = env.get(f"sequencer_{which}", {})
        host = str(section.get("operator_listen_host", ""))
        if host in ("0.0.0.0", "::"):
            host = socket.getfqdn()
        listening = bool(host) and "operator_listen_port" in section
        values[f"sequencer_operator_{which}_host"] = host if listening else ""
        values[f"sequencer_operator_{which}_port"] = str(section["operator_listen_port"]) if listening else "0"
    settings = env.get("operator_certificates")
    values["operator_certificates_directory"] = str(install_dir / settings["directory"]) if settings else ""
    return values


def refuse_a_placeholder_environment(env: dict, env_path: Path, allowed: bool) -> None:
    """Stop unless the environment is a real one, or the caller has asked for a placeholder by name.

    A placeholder environment file exists as a reminder that other environments will exist. It is not kept up to date
    with dev.toml and most of its values were never chosen, so deploying it by accident would build a venue unlike the
    one that is tested.

    @param[in] env      The environment, as loaded.
    @param[in] env_path The file it was loaded from, for the message.
    @param[in] allowed  Whether --placeholder-environment was given.
    """
    if env.get("env", {}).get("placeholder") is True and not allowed:
        sys.exit(f"error: {env_path} is a placeholder, not a tested configuration: see the notice at the top of the file. "
                 "Bring it up to date with dev.toml before deploying it, or pass --placeholder-environment to deploy it as it is.")


def placeholder_values(env: dict, install_dir: Path, state_dir: Path) -> dict[str, str]:
    """The value of every placeholder in the components' configurations: the environment's settings, and those worked out here.

    @param[in] env         The environment's settings.
    @param[in] install_dir The installation, as an absolute path.
    @param[in] state_dir   Where each component keeps the file of its last trading state.
    """
    namespace = flatten_toml(env)
    # Override paths_install_dir with the resolved absolute path so that any
    # namespace values that reference ${paths_install_dir} expand correctly.
    namespace["paths_install_dir"] = str(install_dir)
    # CPU registry files live under install_dir/run/.  This is the only place
    # that decides where, so the env TOMLs carry no value for it: two
    # installations on one machine must not share a registry.  The absolute paths
    # are injected here so operators can see the resolved paths in installed/etc/.
    cpu_run_dir = install_dir / "run"
    cpu_registry_path = cpu_run_dir / "pubsub_cpu_registry"
    cpu_registry_lock_path = cpu_run_dir / "pubsub_cpu_registry.lock"
    namespace["shared_reactor_cpu_registry_shm_path"] = str(cpu_registry_path)
    namespace["shared_reactor_cpu_registry_lock_file"] = str(cpu_registry_lock_path)
    # Written below by resolve_cpu_layout(); the path is injected here because
    # the component TOMLs are expanded before the layout is computed, and it is
    # this file that decides where run/ lives.
    namespace["shared_reactor_cpu_layout_file"] = str(cpu_run_dir / "cpu_layout.toml")
    # How many matching engine publishers the leading sequencer waits for at the end of day: those the environment
    # starts. Counted here rather than declared, so that it cannot disagree with the components the environment lists
    # (docs/venue/start_and_end_of_day.md, section 4.2).
    namespace["end_of_day_publishers"] = str(publishers_started(env))
    # Where the publishers serve the technical_events topic, for the arbiters, the witness and the authentication services
    # (docs/venue/start_and_end_of_day.md, section 4.4, decision 10c).
    namespace.update(technical_events_publishers(env))
    # The file of each firm's share and each comp id's firm, which db/export_credentials.py writes and the leading sequencer
    # reads at start (docs/availability/the_record_of_commands_never_stops_trading.md, section 5).
    # Where the administration service asks the sequencers, as an operator, to change a firm's share for today (section 5.1).
    # And the drop copy service's file of sessions, written here, and the directory of its files of numbers (docs/venue/drop_copy.md). And
    # the order activity recorder's files of trusted certificates, made absolute. And whether the matching engine publishers measure how far
    # behind the recorder is, and the age at which they report it. And how long the leading recorder goes on after the end of the day.
    namespace.update({"sequencer_firm_shares_file": str(install_dir / "etc" / "sequencer" / "firm_shares.toml"),
                      **sequencer_operator_listeners(env, install_dir), **drop_copy_namespace(env, install_dir),
                      **recorder_namespace(env, install_dir), **recorder_backlog_namespace(env),
                      **recorder_end_of_day_namespace(env)})
    # Where each component keeps the file of its last trading state, which outlives the day: the environment's run directory,
    # made absolute as the install directory is, or the installation's own when one is given on the command line
    # (docs/venue/start_and_end_of_day.md, section 4.2, decision 5).
    namespace["last_state_dir"] = str(state_dir)
    return namespace


def environment_to_deploy(env_path: Path, placeholder_allowed: bool) -> environment_file.Environment:
    """The environment described by the file at @p env_path. Stops, saying why, if the file cannot be used, if it puts a program on the
    wrong machine, or if it is a placeholder and @p placeholder_allowed is false."""
    try:
        environment = environment_file.read_environment(env_path)
        environment_file.check_layout(environment.settings, env_path)
    except environment_file.EnvironmentFileError as error:
        sys.exit(f"error: {error}")
    refuse_a_placeholder_environment(environment.settings, env_path, placeholder_allowed)
    return environment


def main() -> None:
    """Reads the arguments and the environment file, then deploys: unpacks the release if one is given, expands each
    configuration's placeholders, makes the certificates, and sets up the database unless told not to."""
    args = parse_args()

    env_path = (
        args.env.resolve()
        if args.env.is_absolute()
        else (_PROJECT_ROOT / args.env).resolve()
    )
    if not env_path.is_file():
        sys.exit(f"error: env file not found: {env_path}")
    environment = environment_to_deploy(env_path, args.placeholder_environment)
    env = environment.settings
    if args.db_port is not None:
        override_db_port(env, args.db_port)
    check_admin_service_db_url(env)

    if args.install_dir is not None:
        install_dir = args.install_dir.resolve()
    else:
        # On Rocky or Red Hat 8 a relative install directory carries the platform's suffix, as build.py's staging
        # directory does, so that a deployment there cannot write over the development host's tree.
        install_dir = target_platform.environment_path(_PROJECT_ROOT, env["paths"]["install_dir"])

    print("=== deploy.py ===")
    print(f"  env         : {env_path}")
    print(f"  install dir : {install_dir}")
    if args.artefact:
        print(f"  artefact    : {args.artefact.resolve()}")
    print()

    # Step 1: unpack artefact
    if args.artefact:
        artefact_path = args.artefact.resolve()
        if not artefact_path.is_file():
            sys.exit(f"error: artefact not found: {artefact_path}")
        print("=== unpacking artefact ===")
        unpack_artefact(artefact_path, install_dir)
        print()

    # Step 2: template expansion
    print("=== expanding templates ===")
    cpu_run_dir = install_dir / "run"
    cpu_run_dir.mkdir(parents=True, exist_ok=True)
    state_dir = cpu_run_dir if args.install_dir else target_platform.environment_path(_PROJECT_ROOT, env["paths"]["run_dir"])
    namespace = placeholder_values(env, install_dir, state_dir)

    # Nothing else clears these -- they are ordinary files, not tmpfs entries that
    # a reboot would remove -- so a fresh install starts from an empty registry
    # rather than inheriting core claims recorded by a previous install.
    for stale in (Path(namespace["shared_reactor_cpu_registry_shm_path"]), Path(namespace["shared_reactor_cpu_registry_lock_file"])):
        if stale.exists():
            stale.unlink()
            print(f"removed stale {stale.name}")

    # Resolve WAL directory paths relative to install_dir when not absolute.
    # The sequencer binary requires an absolute path; the environment files store them as
    # relative paths so they stay portable across machines and containers.
    #
    # PUBSUB_WAL_ROOT overrides that root for one machine only, for the write-ahead logs, the small
    # state files the venue syncs, and the open-order regions (below). The name says WAL because the write-ahead log came first. Those files are
    # measurably better on a device of their own mounted lazytime -- see
    # docs/operations/filesystem_requirements.md -- but which device that is cannot go in an
    # environment file, because dev.toml serves both the Linux Mint host
    # and the Rocky/RHEL8 container, and a path that exists on one would be silently created on
    # the container's own filesystem on the other. So the machine says where its disk is, and
    # the environment file says only that the log wants a directory.
    wal_root = os.environ.get("PUBSUB_WAL_ROOT")
    if wal_root:
        wal_root_path = Path(wal_root)
        if not wal_root_path.is_dir():
            print(f"error: PUBSUB_WAL_ROOT is set to {wal_root}, which is not a directory", file=sys.stderr)
            sys.exit(1)
        print(f"PUBSUB_WAL_ROOT is set: write-ahead logs, the venue's small state files and the open-order regions go under {wal_root_path}")

    # Every write-ahead log: the sequencers' and the matching engine publishers'. A relative path
    # left unresolved would be taken relative to the directory the component runs in, which is its
    # configuration directory, so a publisher's log would land under etc/. A publisher log already
    # there from an earlier deployment is moved to where it now belongs.
    for key in ("sequencer_primary_wal_directory", "sequencer_secondary_wal_directory", "matching_engine_publisher_primary_wal_directory",
                "matching_engine_publisher_secondary_wal_directory"):
        if key in namespace:
            configured = Path(namespace[key])
            wal_path = configured
            if not configured.is_absolute():
                wal_path = (Path(wal_root) / configured) if wal_root else (install_dir / configured)
                left_under_etc = install_dir / "etc" / "matching_engine_publisher" / configured
                if key.startswith("matching_engine_publisher") and left_under_etc.is_dir() and not wal_path.exists():
                    wal_path.parent.mkdir(parents=True, exist_ok=True)
                    shutil.move(str(left_under_etc), str(wal_path))
                    print(f"moved {left_under_etc} to {wal_path}")
                    if not any(left_under_etc.parent.iterdir()):
                        left_under_etc.parent.rmdir()
            wal_path.mkdir(parents=True, exist_ok=True)
            namespace[key] = str(wal_path)

    # The venue's small state files -- the matching engines' epoch files and the arbiters' lease
    # promise records -- go with the write-ahead logs. Each is written and synced before the vote or
    # change of leadership it records takes effect, on the thread that handles leases.
    #
    # The matching engines' open-order regions go there too, because each is a memory-mapped file
    # that the engine writes on every order and every cancel, on the thread that applies them. On a
    # filesystem mounted without lazytime, a write through the mapping to a page that the kernel has
    # just written back to disk traps into the kernel, which updates the file's modification time
    # through the filesystem's journal; if a journal commit is under way, the engine's thread waits
    # for it. That is the stall the write-ahead log suffered before it moved to a lazytime filesystem
    # (BUG-0070), and the open-order regions are the same kind of file. lazytime keeps the time in
    # memory and leaves it out of the journal, so the write goes on without waiting.
    #
    # The cost of sharing the filesystem: a region is a large file (about 500 MB as configured) that
    # the engine creates in full when it finds none, and on ext4 a sync of any small file waits for the
    # data of newly written blocks on the same filesystem to reach the disk. A promise record synced
    # while a region is being created beside it waits for the region; measured on 2026-10-03, 2.3
    # seconds (BUG-0107). A slow promise record now delays only the grant it records, not the thread
    # that handles leases. See docs/operations/filesystem_requirements.md.
    #
    # All are files rather than directories, so it is the parent that gets created. The epoch file
    # is written when leadership first moves, and its absence reads as generation zero, which is
    # what a new deployment should start from; the region is created by the engine at startup, and
    # its absence means no orders were open, which is likewise right for a new deployment. A file an
    # earlier deployment put in the other place is moved to where it now belongs, and each move is
    # printed, so that changing where these files live loses no open orders and no epochs.
    region_keys = ("matching_engine_order_book_region_path", "matching_engine_secondary_order_book_region_path")
    for key in ("matching_engine_epoch_state_file", "matching_engine_secondary_epoch_state_file", "arbiter_primary_lease_promise_file",
                "arbiter_secondary_lease_promise_file") + region_keys:
        if key in namespace:
            configured = Path(namespace[key])
            state_path = configured
            if not configured.is_absolute():
                goes_with_logs = bool(wal_root)
                state_path = (Path(wal_root) / configured) if goes_with_logs else (install_dir / configured)
                other_place = (install_dir / configured) if goes_with_logs else ((Path(wal_root) / configured) if wal_root else None)
                state_path.parent.mkdir(parents=True, exist_ok=True)
                if other_place is not None and other_place != state_path:
                    # Each file may have companions beside it: an engine's epoch file its lease promise
                    # record, and an arbiter's promise record the statements it holds from component
                    # leaders. They move with it.
                    companions = ("", ".lease_promise", ".component_statements")
                    for earlier, later in ((Path(str(other_place) + suffix), Path(str(state_path) + suffix)) for suffix in companions):
                        if earlier.exists() and not later.exists():
                            shutil.move(str(earlier), str(later))
                            print(f"moved {earlier} to {later}")
            state_path.parent.mkdir(parents=True, exist_ok=True)
            namespace[key] = str(state_path)

    provide_identifier_secrets(install_dir, namespace)

    remove_configurations_left_out(install_dir, environment.configurations_left_out)
    (install_dir / "environment_deployed.txt").write_text(environment_file.settings_with_sources(environment), encoding="utf-8")
    expand_templates(install_dir, namespace, map_config_files_to_components(env, install_dir))
    patch_jar_properties(env, install_dir, namespace)
    print()

    # Step 3: CPU core layout.  Runs on the target machine and reads its real
    # topology, so the same declaration resolves differently on a 32-core
    # workstation, a 20-core host or a VM.
    print("=== resolving CPU core layout ===")
    resolve_cpu_layout(env, install_dir, cpu_run_dir, no_ha=args.no_ha)
    print()

    # Step 4: TLS certificates
    if not args.skip_certs:
        print("=== generating TLS certificates ===")
        generate_tls_certs(env, install_dir, force=args.force_certs)
        generate_operator_certificates(env, install_dir, force=args.force_certs)
        print()

    # Steps 5-7: database and credentials
    if not args.skip_db:
        if not args.skip_create_db:
            print("=== creating database ===")
            run_create_db(env, args.drop_db, args.sudo_postgres, args.liquibase_contexts)
            print()

        print("=== provisioning FIX credentials ===")
        provision_fix_credentials(env)
        print()

        print("=== exporting credentials ===")
        run_export_credentials(env, install_dir)
        print()

    # Step 8: Kafka
    set_up_kafka(env, install_dir, renew_certificates=args.force_certs)

    print("=== done ===")


if __name__ == "__main__":
    main()
