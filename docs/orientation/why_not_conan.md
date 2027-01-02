# Why the project does not use Conan

Conan is a package manager for C and C++. It fetches the libraries a project needs, builds them if there is no build ready
for the compiler in use, and tells CMake where they are. **It has been considered for this project, and the decision
is not to use it.** This page gives the reasons, and says what would change the decision.

## What the project does instead

Each third-party C++ library is installed in a directory of its own version, under the directory that `THIRDPARTY_DIR` names. The
version of each is given in an environment variable, such as `FMT_VERSION`, which `scripts/devsetup.sh` and `scripts/build.sh` set.
CMake finds each library with `find_package`, and stops if the version named is not there. The libraries that need it have a
build script in `scripts/`, such as `build_librdkafka.sh`. See [Building](building.md).

## What is not a reason

- **The libraries would not have to support Conan.** A file called a recipe says where a library's source is and how to build it. It
  is kept outside the library, and usually written by somebody else. The public collection of recipes is called ConanCenter.
- **Conan would not replace CMake.** It works beside it. The project finds its libraries with `find_package` already, so
  few lines of its CMake files would change.
- **Conan is not too little used.** It is well established, and ConanCenter has recipes for all eleven C++ libraries the project uses.

## The reasons

**1. It would solve a problem the project does not have.** There are eleven libraries, and their versions seldom change. The way they
are installed works on both platforms the project supports, Linux Mint and Rocky Linux 8.

**2. Several libraries are built in a particular way, and that work would remain.** It would move from the build scripts into
recipes of the project's own, which would have to be maintained in place of the public ones:

- librdkafka is built without C11 threads, because ThreadSanitizer crashes with them. There is also a second build of it, with Kerberos.
- Avro is built to use the project's own copy of fmt, which takes a change to one line of Avro's CMake file.
- cpptrace is built with libdwarf from an unpacked release, because it otherwise fetches libdwarf with git during the build.

**3. The recipes in ConanCenter are limited in the versions they offer.** There is a recipe for every library the project uses, but each recipe offers only
certain versions. For GoogleTest, cpptrace and Avro it offers one, and for librdkafka two. On 2 January 2027 it had the version the
project uses for seven of the eleven:

| Library | The project uses | In ConanCenter |
|---|---|---|
| fmt | 12.1.0 | yes |
| argparse | 3.2 | yes |
| toml++ | 3.4.0 | yes |
| prometheus-cpp | 1.3.0 | yes |
| cpptrace | 1.0.4 | yes |
| Google Benchmark | 1.9.5 | yes |
| Avro | 1.12.2 | yes |
| Quill | 11.0.2 | no, other versions only |
| GoogleTest | 1.17.0 | no, only 1.18.0 |
| robin-map | 1.4.1 | no, 1.4.0 is the newest |
| librdkafka | 2.15.1 | no, 2.14.2 is the newest |

This has three consequences:

- **The project could not choose its versions freely.** It would have to use the ones offered, and so move four libraries to other
  versions, two of them, librdkafka and robin-map, to older ones. Or it would have to write and maintain recipes for its own versions.
- **A new version would arrive when somebody else added it.** A correction to a library, for a security fault perhaps, could be
  released by its authors and not be in ConanCenter yet. With the build scripts, the project can use a release on the day it is made.
- **It matters most for librdkafka,** where the version is not a matter of taste. Each new one is tested with
  `scripts/kafka_client_test.py` before it is used, because that finds out whether the library can lose events.

**4. The libraries would still have to be built from source.** The builds that ConanCenter offers for Linux are made with GCC 11. Rocky
Linux 8 has GCC 8.5, whose C++ standard library is older, so Conan would build each library on that platform just as the scripts do.

**5. The project has to build on a machine with no access to the internet.** The build scripts work from releases that have been downloaded
already. Conan expects a server to fetch from. Without access to the internet, that means running a package server, or
copying a filled Conan cache to each machine. Either is more work than copying the releases.

**6. Everybody who builds the project would need it.** They would have to install Conan, and learn enough of it to put right a
build that fails.

## What would change the decision

Any of these would be a reason to look at it again:

- The number of C++ libraries grows well beyond what the build scripts can manage comfortably.
- Several projects come to share the same libraries, so that building each one once and sharing it would save real work.
- The project is built where a server of Conan packages is already run and looked after by somebody else.

In the last case the project could support Conan without depending on it. A file listing the libraries would be added for those who use
Conan, and the build scripts would stay for everybody else. The best first trial is cpptrace with GCC 8.5 and no
access to the internet, because it is the library that tries to fetch another while it is being built.

## See also

- [Building](building.md)
- [Back to Orientation](../orientation/README.md)
