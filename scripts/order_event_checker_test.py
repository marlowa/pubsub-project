#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
order_event_checker_test.py -- test the order event checker with a real Kafka and schema registry.

It deploys to a directory of its own, which sets up Kafka, the schema registry and the checker's permissions. Then it has Maven run
java/order-event-checker's TopicReaderKafkaTest, which publishes streams of events as the order activity recorder's user, and checks
what the checker says of each: one that is right, and others with an event missing, two exchanged, a repeat altered, and an event that
cannot be decoded.

It is not part of the build, because it needs a Kafka release and an Apicurio Registry release. It takes free ports, writes only to
tmp/order_event_checker_test under the directory it is run from, which it empties first, and takes about two minutes.

The exit status is 0 only if every test passed.

Usage:
    ./scripts/order_event_checker_test.py --kafka ~/kafka_2.13-4.3.1 --apicurio ~/apicurio-registry-app-3.4.0
"""

from __future__ import annotations

import os
import re
import subprocess
import sys

import development_kafka
import development_schema_registry
from deployment_under_test import PROJECT_ROOT, Deployment, new_deployment, read_command_line

TESTS = 7


def run_java_tests(deployment: Deployment) -> int:
    """Runs the Java tests against the deployment's Kafka, and returns Maven's exit status, or 1 if any test was left out."""
    configuration = deployment.install_dir / "etc" / "order_event_checker" / "config" / "order_event_checker.toml"
    result = subprocess.run(["mvn", "--batch-mode", "test", "-Dtest=TopicReaderKafkaTest"], cwd=PROJECT_ROOT / "java" / "order-event-checker",
                            env={**os.environ, "PUBSUB_CHECKER_TEST_CONFIGURATION": str(configuration),
                                 "PUBSUB_CHECKER_TEST_SCHEMA": str(deployment.install_dir / "schemas" / "declared" / "OrderEvent.avsc")},
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
    print(result.stdout)
    if result.returncode == 0 and re.search(rf"Tests run: {TESTS}, Failures: 0, Errors: 0, Skipped: 0", result.stdout) is None:
        print(f"FAILED: not all of the {TESTS} tests were run")
        return 1
    return result.returncode


def main() -> int:
    """Reads the command line, deploys and runs the tests."""
    build, _ = read_command_line(__doc__, [])
    deployment = new_deployment("order_event_checker_test", build)
    result = deployment.deploy()
    if result.returncode != 0:
        print(f"the deployment failed: {result.stdout[-3000:]}")
        return 1
    run_dir = deployment.install_dir / "run"
    with development_kafka.running(deployment.env, deployment.install_dir, run_dir), \
         development_schema_registry.running(deployment.env, deployment.install_dir, run_dir):
        status = run_java_tests(deployment)
    print("every test passed" if status == 0 else "FAILED")
    return 0 if status == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
