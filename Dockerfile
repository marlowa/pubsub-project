FROM rockylinux:8

# System build tools
RUN dnf install -y \
    gcc \
    gcc-c++ \
    git \
    cmake \
    make \
    python3.12 \
    findutils \
    wget \
    tar \
    which \
    perl \
    libatomic \
    numactl-devel \
    sudo \
    openssl \
    openssl-devel \
    zlib-devel \
    libzstd-devel \
    libcurl-devel \
    epel-release \
    && dnf install -y lcov \
    && alternatives --set python3 /usr/bin/python3.12 \
    && dnf clean all

# clang-tidy, for the include check scripts/build.py runs on each C++ file as it is compiled: misc-include-cleaner, which
# needs clang-tidy 17 or later. Rocky 8's AppStream gives clang-tidy 22. Without it the build goes on without the check.
RUN dnf install -y clang-tools-extra \
    && dnf clean all

# The run-time libraries of GCC's ThreadSanitizer and AddressSanitizer, for scripts/build.py --tsan and --asan. Without
# them a program built with -fsanitize=thread or -fsanitize=address does not link.
RUN dnf install -y libtsan libasan \
    && dnf clean all

# PostgreSQL — use the version native to Rocky 8 (matches RHEL8 target environment).
# initdb is done at runtime by docker-entrypoint.sh, not here.
RUN dnf install -y postgresql-server postgresql \
    && dnf clean all

# Java 17 JDK — discover the versioned path and create a stable symlink for JAVA_HOME
RUN dnf install -y java-17-openjdk-devel \
    && dnf clean all \
    && java_home=$(dirname $(dirname $(readlink -f /usr/bin/java))) \
    && ln -sfn "${java_home}" /usr/lib/jvm/java-17-current
ENV JAVA_HOME=/usr/lib/jvm/java-17-current
ENV PATH="${JAVA_HOME}/bin:${PATH}"

# What the development environment's schema registry needs (docs/pubsub/oar_external_stream.md, section 8.2): Java 21 for Apicurio
# Registry, and Apache httpd, which stands in front of it. After Java 17, so that JAVA_HOME and the java on PATH stay Java 17.
RUN dnf install -y java-21-openjdk-headless httpd httpd-tools mod_ssl \
    && dnf clean all

# The Kafka and Apicurio Registry releases that the development environment runs for the order activity recorder. They are
# not installed in the image. They are unpacked in the third-party directory of the machine running the container, which
# the container mounts at /development/3rdparty: Kafka 4.3.1 as kafka_2.13-4.3.1, which runs on the Java 17 above, and
# Apicurio Registry 3.4.0 as apicurio-registry-3.4.0, which runs on Java 21. scripts/devsetup.sh names the same directories.
ENV PUBSUB_KAFKA_DIRECTORY=/development/3rdparty/kafka_2.13-4.3.1
ENV PUBSUB_APICURIO_DIRECTORY=/development/3rdparty/apicurio-registry-3.4.0

# What logging in to Kafka with Kerberos needs, in a build made with the CMake option ENABLE_KAFKA_KERBEROS: Cyrus SASL, for
# scripts/build_librdkafka.sh --kerberos, and a Kerberos server and kinit for the tests.
RUN dnf install -y cyrus-sasl-devel cyrus-sasl-gssapi krb5-server krb5-workstation \
    && dnf clean all

# Maven — use the version from the Rocky 8 repos (3.5.x) to match the RHEL8 target environment
RUN dnf install -y maven \
    && dnf clean all

# Python tooling for the DSL test suite and linting. The image runs Python 3.12, the version the RHEL8 host runs, so
# that pylint, pytest and the pybind11 extension build behave here as they do there. python3.12-devel supplies Python.h,
# needed to compile the generated extension, and pybind11 from pip supplies the module and its cmake directory: the DSL
# tests import pybind11 and give its cmake directory to cmake as pybind11_DIR. pylint and pybind11 are pinned to the
# versions python/pyproject.toml pins, so that this image, the development machine and the RHEL8 host run the same
# checks. pip is run as python3.12's own module, so that the packages go to that Python and no other.
RUN dnf install -y python3.12-pip python3.12-devel \
    && dnf clean all \
    && python3.12 -m pip install pytest pylint==4.0.5 gcovr pybind11==3.0.4

# Liquibase — copied from the host installation in docker-deps/ (no internet required)
COPY docker-deps/liquibase /opt/liquibase
RUN ln -s /opt/liquibase/liquibase /usr/bin/liquibase

# Doxygen and graphviz for the documentation build. Neither is in BaseOS,
# AppStream or EPEL: on Rocky 8 doxygen lives in the powertools repo, which is
# disabled by default (the RHEL8 equivalent is codeready-builder-for-rhel-8-*-rpms).
# The version this pulls is 1.8.14, which is the whole point -- it is the version
# the real RHEL8 build hosts have, and the one the Doxyfile is written for. Without
# it this container cannot validate the docs build on the target toolchain, which is
# what the container exists to do.
RUN dnf install -y --enablerepo=powertools doxygen graphviz \
    && dnf clean all

# No TeX. The book in docs/book is built only on a machine with a current TeX Live, such as TeX Live 2023: Rocky 8
# provides no package holding glossaries, makeglossaries, cleveref, tex4ebook or make4ht. docs/book/Makefile checks
# for them first and says which are missing.

# TLA+ tools (the TLC model checker), used by scripts/tla_trace_pages.py to reproduce the
# counterexamples of docs/availability/tla/MajorityLeaseHA.tla at install time. Not packaged
# for Rocky 8: it is a single jar, tla2tools.jar, and runs on the Java 17 installed above.
#
# The jar is not downloaded. It is copied from the directory that holds the copy on the machine
# building the image, which docker build is given as a second build input named tla2tools:
#
#   docker build -t pubsub-rhel8 --build-context tla2tools=$THIRDPARTY_DIR/tla2tools-1.8.0 .
#
# Release 1.8.0 on the TLA+ project's GitHub releases page is a pre-release, which that project
# rebuilds and uploads again under the same name, so the file it serves changes from time to time
# and a checksum of it does not stay true. The checksum below is that of the build of 30 October 2026
# (tlaplus revision 090e85c), the one every model in this project has been checked with. The check
# makes sure the image holds that build and no other; a different file stops the image build here.
# Without the --build-context argument, docker build stops at the COPY line, because it then looks
# for an image named tla2tools.
ARG TLA_TOOLS_VERSION=1.8.0
ARG TLA_TOOLS_SHA256=011267fca25d0752cf18894dd585cd28b96960c112ea8a20b823ea770e7e10cd
COPY --from=tla2tools tla2tools.jar /opt/tla2tools-${TLA_TOOLS_VERSION}/tla2tools.jar
RUN echo "${TLA_TOOLS_SHA256}  /opt/tla2tools-${TLA_TOOLS_VERSION}/tla2tools.jar" | sha256sum -c -
ENV TLA2TOOLS_JAR=/opt/tla2tools-1.8.0/tla2tools.jar

# Configure git to allow /workspace
RUN git config --global --add safe.directory /workspace

COPY scripts/docker-entrypoint.sh /usr/local/bin/docker-entrypoint.sh
RUN chmod +x /usr/local/bin/docker-entrypoint.sh

WORKDIR /workspace
ENTRYPOINT ["/usr/local/bin/docker-entrypoint.sh"]
CMD ["/bin/bash"]
