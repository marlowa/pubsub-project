# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The schema registry a development environment runs for itself, on one machine: the components "schema_registry" and
"schema_registry_web_server" of environments/dev.toml.

The first is Apicurio, which keeps its data in the development environment's Kafka and accepts connections only from this machine. The
second is Apache httpd, which accepts encrypted connections, checks user names and passwords, and tells Apicurio who is asking
(docs/pubsub/oar_external_stream.md, section 8.2).

scripts/deploy.py calls prepare(), which makes the web server's certificate, its users and the configuration of both, from the
environment file's [schema_registry] section. scripts/devenv.py then starts and stops both with the venue's own components. deploy.py
itself holds running() open while it registers the schemas."""

from __future__ import annotations

import contextlib
import os
import re
import shutil
import subprocess
from collections.abc import Iterator
from pathlib import Path

import certificates
import development_servers
import kafka_administration
from kafka_administration import KafkaError
from schema_registry import SchemaRegistry

COMPONENT = "schema_registry"
WEB_SERVER_COMPONENT = "schema_registry_web_server"
APICURIO_DIRECTORY_VARIABLE = "PUBSUB_APICURIO_DIRECTORY"
JAVA_HOME_VARIABLE = "PUBSUB_JAVA_21_HOME"

# The modules of httpd that the configuration uses. Some builds of httpd have some of them built in, so only those found as files are loaded.
_MODULES = ("mpm_event", "unixd", "authn_core", "authn_file", "authz_core", "authz_user", "auth_basic", "headers", "proxy", "proxy_http", "ssl",
            "socache_shmcb", "log_config")
_MODULE_DIRECTORIES = ("/usr/lib64/httpd/modules", "/usr/lib/apache2/modules")


def _directory(install_dir: Path) -> Path:
    return install_dir / "etc" / "schema_registry"


def _settings_file(install_dir: Path) -> Path:
    return _directory(install_dir) / "application.properties"


def _web_server_file(install_dir: Path) -> Path:
    return _directory(install_dir) / "httpd.conf"


def apicurio_directory() -> Path:
    """The unpacked Apicurio Registry release that is run."""
    configured = os.environ.get(APICURIO_DIRECTORY_VARIABLE, "")
    directory = Path(configured).expanduser()
    if not configured or not (directory / "quarkus-run.jar").is_file():
        raise KafkaError(f"the environment variable {APICURIO_DIRECTORY_VARIABLE} must name the directory of an unpacked Apicurio Registry release, which the "
                         f"development environment runs. It is {configured or 'not set'}")
    return directory


def java() -> Path:
    """A Java of version 21 or later, which Apicurio needs: the one PUBSUB_JAVA_21_HOME names, or else one installed in the usual place, or
    else the one on PATH."""
    configured = os.environ.get(JAVA_HOME_VARIABLE, "")
    if configured:
        candidates = [Path(configured).expanduser() / "bin" / "java"]
    else:
        candidates = sorted(Path("/usr/lib/jvm").glob("java-21-*/bin/java")) + [Path(found) for found in [shutil.which("java")] if found]
    for candidate in candidates:
        if candidate.is_file():
            answer = subprocess.run([str(candidate), "-version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=False).stdout
            version = re.search(r'version "(\d+)', answer)
            if version is not None and int(version.group(1)) >= 21:
                return candidate
    raise KafkaError("Apicurio Registry needs Java 21 or later, and none was found. Install java-21-openjdk-headless (openjdk-21-jre-headless on Mint), or "
                     f"name the directory of another in the environment variable {JAVA_HOME_VARIABLE}")


def _installed_program(*names: str) -> str:
    """The first of some programs that is installed. httpd is called apache2 on Mint, and is in a directory that is not on every user's
    PATH."""
    search = os.environ.get("PATH", "") + os.pathsep + "/usr/sbin"
    for name in names:
        found = shutil.which(name, path=search)
        if found is not None:
            return found
    raise KafkaError(f"{' or '.join(names)} is not installed. The development schema registry needs Apache httpd: the packages httpd, httpd-tools and "
                     "mod_ssl on RHEL 8, or apache2 and apache2-utils on Mint")


def server_command(component: str, install_dir: Path) -> list[str]:
    """The command that runs one of the two servers."""
    settings_file = _settings_file(install_dir) if component == COMPONENT else _web_server_file(install_dir)
    if not settings_file.is_file():
        raise KafkaError(f"there is no {settings_file}: deploy the venue with [oar] enabled = true in the environment file first")
    if component == WEB_SERVER_COMPONENT:
        return [_installed_program("httpd", "apache2"), "-f", str(settings_file), "-DFOREGROUND"]
    # Java otherwise writes files of its own under /tmp.
    return [str(java()), "-Xmx512m", "-XX:-UsePerfData", f"-Djava.io.tmpdir={install_dir / 'run'}", f"-Dsmallrye.config.locations={settings_file}",
            "-jar", str(apicurio_directory() / "quarkus-run.jar")]


def server_environment(component: str, env: dict) -> dict[str, str]:
    """The environment variables a server needs besides those of its caller: for Apicurio, the password it gives Kafka, which its
    configuration refers to."""
    if component == WEB_SERVER_COMPONENT:
        return {}
    variable = env["schema_registry"]["kafka_password_environment_variable"]
    return {variable: kafka_administration.password_for_login(kafka_administration.required_password(env, variable))}


def prepare(env: dict, install_dir: Path) -> None:
    """Makes what the two servers need, and gives Apicurio's user its permissions in Kafka, which must be running. The web server's certificate
    is signed by the certificate authority of the development Kafka, which must have been made already, and is made again when that authority
    is newer."""
    directory = _directory(install_dir)
    directory.mkdir(parents=True, exist_ok=True)
    (install_dir / "log" / "schema_registry").mkdir(parents=True, exist_ok=True)
    (install_dir / "run").mkdir(parents=True, exist_ok=True)
    authority = install_dir / env["oar"]["kafka"]["registry"]["trusted_certificates_file"]
    certificate = directory / "web_server.crt"
    if not certificate.exists() or certificate.stat().st_mtime < authority.stat().st_mtime:
        certificates.generate_signed_certificate(certificate, certificate.with_suffix(".key"), "localhost",
                                                 ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment",
                                                  "extendedKeyUsage=serverAuth", "subjectAltName=DNS:localhost,IP:127.0.0.1"],
                                                 authority, authority_key=authority.with_suffix(".key"))
        print(f"  generated: {certificate.relative_to(install_dir)}")
    _write_users(env, install_dir, directory / "users")
    # Apicurio's user is no superuser, here as in production, so that every run shows that these permissions are enough.
    kafka_administration.KafkaAdministration(env, install_dir).allow_schema_registry(env["schema_registry"]["kafka_username"])
    kafka_administration.write_settings(_settings_file(install_dir), _apicurio_settings(env, install_dir))
    _web_server_file(install_dir).write_text(_web_server_settings(env, install_dir), encoding="utf-8")


def _write_users(env: dict, install_dir: Path, users_file: Path) -> None:
    """Writes the file of users, which holds hashes of their passwords and not the passwords."""
    administrator = env["schema_registry_administrator"]
    users = {administrator["username"]: administrator["password_environment_variable"],
             env["oar"]["kafka"]["registry"]["username"]: env["schema_registry"]["reader_password_environment_variable"],
             **{consumer.registry_username: consumer.registry_password_environment_variable for consumer in kafka_administration.consumers(env, install_dir)}}
    users_file.unlink(missing_ok=True)
    users_file.touch(mode=0o600)
    for username, variable in users.items():
        # -i reads the password from the standard input, because any user of the machine can read a command line. -B chooses bcrypt.
        result = subprocess.run([_installed_program("htpasswd"), "-iB", str(users_file), username], input=kafka_administration.required_password(env, variable),
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
        if result.returncode != 0:
            raise KafkaError(f"htpasswd failed: {result.stdout.strip()}")


def _apicurio_settings(env: dict, install_dir: Path) -> dict[str, str]:
    settings = env["schema_registry"]
    kafka = env["oar"]["kafka"]
    return {
        "quarkus.http.host": "127.0.0.1",
        "quarkus.http.port": str(settings["port"]),
        "quarkus.management.host": "127.0.0.1",
        "quarkus.management.port": str(settings["management_port"]),
        # It believes the headers that the web server adds to say who is asking.
        "apicurio.authn.enabled": "true",
        "apicurio.authn.proxy-header.enabled": "true",
        "apicurio.auth.role-based-authorization": "true",
        "quarkus.oidc.tenant-enabled": "false",
        # Its data is kept in Kafka. Otherwise it would be kept in memory, and lost when the registry stops.
        "apicurio.storage.kind": "kafkasql",
        "apicurio.kafkasql.bootstrap.servers": ",".join(kafka["bootstrap_servers"]),
        "apicurio.kafka.common.security.protocol": "SASL_SSL",
        "apicurio.kafka.common.sasl.mechanism": "SCRAM-SHA-512",
        "apicurio.kafka.common.sasl.jaas.config":
            'org.apache.kafka.common.security.scram.ScramLoginModule required '
            f'username="{settings["kafka_username"]}" password="${{{settings["kafka_password_environment_variable"]}}}";',
        "apicurio.kafka.common.ssl.truststore.type": "PEM",
        "apicurio.kafka.common.ssl.truststore.location": str(install_dir / kafka["trusted_certificates_file"]),
    }


def _web_server_settings(env: dict, install_dir: Path) -> str:
    directory = _directory(install_dir)
    log_directory = install_dir / "log" / "schema_registry"
    settings = env["schema_registry"]
    port = env["oar"]["kafka"]["registry"]["url"].split("/")[2].rsplit(":", 1)[1]
    modules = next((Path(found) for found in _MODULE_DIRECTORIES if Path(found).is_dir()), None)
    if modules is None:
        raise KafkaError(f"httpd's modules are in none of {', '.join(_MODULE_DIRECTORIES)}")
    if not (modules / "mod_ssl.so").is_file():
        raise KafkaError(f"httpd has no module for encrypted connections in {modules}: install the package mod_ssl")
    loaded = "\n".join(f"LoadModule {name}_module {modules / f'mod_{name}.so'}" for name in _MODULES if (modules / f"mod_{name}.so").is_file())
    return f"""# Written by scripts/development_schema_registry.py each time the venue is deployed.
ServerRoot "{directory}"
ServerName localhost
DefaultRuntimeDir "{install_dir / 'run'}"
PidFile "{install_dir / 'run' / 'schema_registry_httpd.pid'}"
ErrorLog "{log_directory / 'httpd_error.log'}"
{loaded}
LogFormat "%t %u \\"%r\\" %>s" requests
CustomLog "{log_directory / 'httpd_requests.log'}" requests
Listen 127.0.0.1:{port} https
<VirtualHost 127.0.0.1:{port}>
    SSLEngine on
    SSLProtocol -all +TLSv1.2 +TLSv1.3
    SSLCertificateFile "{directory / 'web_server.crt'}"
    SSLCertificateKeyFile "{directory / 'web_server.key'}"
    <Location "/">
        AuthType Basic
        AuthName "Schema registry"
        AuthBasicProvider file
        AuthUserFile "{directory / 'users'}"
        Require valid-user
        # "set" replaces whatever the client sent under these names.
        RequestHeader set X-Forwarded-User "expr=%{{REMOTE_USER}}"
        RequestHeader set X-Forwarded-Groups "sr-readonly"
        RequestHeader set X-Forwarded-Groups "sr-admin" "expr=%{{REMOTE_USER}} == '{env['schema_registry_administrator']['username']}'"
        RequestHeader unset Authorization
    </Location>
    # retry=0: ask Apicurio again at once after a failure, so that a registry that has just started is found.
    ProxyPass "/health/ready" "http://127.0.0.1:{settings['management_port']}/health/ready" retry=0
    ProxyPass "/apis/" "http://127.0.0.1:{settings['port']}/apis/" retry=0
</VirtualHost>
"""


@contextlib.contextmanager
def running(env: dict, install_dir: Path, run_dir: Path) -> Iterator[None]:
    """Has both servers running inside a with block, with the registry ready. Whichever is not running already is started, and stopped again
    at the end. An environment with no [schema_registry] section uses a registry that somebody else runs, and for that nothing is
    started. The development Kafka must be running."""
    with contextlib.ExitStack() as servers:
        for component in (COMPONENT, WEB_SERVER_COMPONENT) if "schema_registry" in env else ():
            if not development_servers.is_running(run_dir, component):
                output_file = install_dir / "log" / "schema_registry" / f"{component}_started_for_a_script.out"
                servers.enter_context(development_servers.started(component, server_command(component, install_dir), server_environment(component, env),
                                                                  run_dir, output_file))
        try:
            SchemaRegistry(env, install_dir).wait_until_ready()
        except KafkaError as error:
            if "schema_registry" in env:
                raise KafkaError(f"{error}. What the registry and its web server wrote is in {install_dir / 'log' / 'schema_registry'}") from error
            raise
        yield
