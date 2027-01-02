// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <cstring>

#include <filesystem>
#include <memory>
#include <string>
#include <tuple>
#include <utility>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <fmt/format.h>

#include <pubsub_itc_fw/FileDescriptor.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>
#include <pubsub_itc_fw/UnixSocketFile.hpp>

namespace pubsub_itc_fw {

namespace {

constexpr int connections_waiting = 16;

// A file in a directory that has been opened and checked.
struct Place {
    FileDescriptor directory;
    std::string name;
    sockaddr_un address{};
};

// Opens the directory of a path and checks it. Returns the place, and the reason if the path may not be used.
std::tuple<Place, std::string> open_place(const std::string& path) {
    Place place;
    const std::filesystem::path whole(path);
    const std::string directory = whole.parent_path().string();
    place.name = whole.filename().string();
    if (!whole.is_absolute() || place.name.empty()) {
        return {Place{}, fmt::format("the path '{}' is not that of a file, beginning at the root directory", path)};
    }
    place.directory = FileDescriptor(open(directory.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    struct stat found {};
    if (!place.directory.is_open() || fstat(place.directory.get(), &found) == -1) {
        return {Place{}, fmt::format("the directory {} cannot be opened: {}", directory, StringUtils::get_errno_string())};
    }
    if ((found.st_mode & static_cast<mode_t>(S_IRWXO)) != 0) {
        return {Place{}, fmt::format("any user of the machine can reach the directory {}, and only its owner and its group may", directory)};
    }
    // Linux limits the path of a Unix domain socket to 107 characters. The path has to be copied into sockaddr_un::sun_path, an array of 108 with the
    // zero at the end (man 7 unix), and neither bind nor connect accepts a longer one. Ordinary files may have paths of up to 4,095, so a directory that
    // is right for every other file of an installation can be too long for a socket.
    //
    // So the directory's own path is never put there. The directory has been opened above, and Linux offers every open descriptor of a program under
    // /proc/self/fd, so /proc/self/fd/7/engine.socket is the file engine.socket in the directory open as descriptor 7. That is short, however long the
    // directory's path is. The file itself is made in the real directory, where it is seen under its ordinary path.
    //
    // Two things follow. /proc must be mounted, as it is on any ordinary Linux machine. And this path means something only to this program, and only while
    // the directory is open, so it must not be given to another program or kept: each program makes its own from the ordinary path.
    const std::string from_directory = fmt::format("/proc/self/fd/{}/{}", place.directory.get(), place.name);
    if (from_directory.size() >= sizeof(sockaddr_un::sun_path)) {
        return {Place{}, fmt::format("the name {} is too long for the file of a socket", place.name)};
    }
    place.address.sun_family = AF_UNIX;
    std::memcpy(static_cast<char*>(place.address.sun_path), from_directory.data(), from_directory.size());
    return {std::move(place), ""};
}

FileDescriptor make_socket() {
    return FileDescriptor(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
}

// Connects, and returns 0 or the error number.
int connect_to(const FileDescriptor& made, const Place& place) {
    while (::connect(made.get(), reinterpret_cast<const sockaddr*>(&place.address), sizeof(place.address)) == -1) {
        if (errno != EINTR) {
            return errno;
        }
    }
    return 0;
}

// Removes the file of a program that was killed. Returns why there is no room for a new one, or nothing if there is.
std::string remove_file_left_behind(const Place& place, const std::string& path) {
    struct stat found {};
    if (fstatat(place.directory.get(), place.name.c_str(), &found, AT_SYMLINK_NOFOLLOW) == -1) {
        return errno == ENOENT ? "" : fmt::format("{} cannot be looked at: {}", path, StringUtils::get_errno_string());
    }
    if (!S_ISSOCK(found.st_mode)) {
        return fmt::format("there is something other than a socket at {}", path);
    }
    const FileDescriptor trial = make_socket();
    if (!trial.is_open()) {
        return fmt::format("no socket could be made: {}", StringUtils::get_errno_string());
    }
    // Only a socket that nobody listens to refuses. A program that is busy, or that may not be connected to, is there all the same.
    if (connect_to(trial, place) != ECONNREFUSED) {
        return fmt::format("another program is listening at {}", path);
    }
    if (unlinkat(place.directory.get(), place.name.c_str(), 0) == -1 && errno != ENOENT) {
        return fmt::format("the file left at {} could not be removed: {}", path, StringUtils::get_errno_string());
    }
    return "";
}

} // namespaces

UnixSocketFile::~UnixSocketFile() {
    struct stat found {};
    if (fstatat(directory_.get(), name_.c_str(), &found, AT_SYMLINK_NOFOLLOW) == 0 && found.st_dev == device_ && found.st_ino == inode_) {
        unlinkat(directory_.get(), name_.c_str(), 0);
    }
}

UnixSocketFile::UnixSocketFile(std::string path, FileDescriptor directory, std::string name, FileDescriptor listener, dev_t device, ino_t inode)
    : path_(std::move(path)), directory_(std::move(directory)), name_(std::move(name)), listener_(std::move(listener)), device_(device), inode_(inode) {}

std::tuple<std::unique_ptr<UnixSocketFile>, std::string> UnixSocketFile::listen(const std::string& path) {
    auto [place, fault] = open_place(path);
    if (fault.empty()) {
        fault = remove_file_left_behind(place, path);
    }
    if (!fault.empty()) {
        return {nullptr, fault};
    }
    FileDescriptor made = make_socket();
    if (!made.is_open()) {
        return {nullptr, fmt::format("no socket could be made: {}", StringUtils::get_errno_string())};
    }
    if (bind(made.get(), reinterpret_cast<const sockaddr*>(&place.address), sizeof(place.address)) == -1) {
        return {nullptr, fmt::format("the file {} could not be made: {}", path, StringUtils::get_errno_string())};
    }
    struct stat found {};
    if (fstatat(place.directory.get(), place.name.c_str(), &found, AT_SYMLINK_NOFOLLOW) == -1) {
        return {nullptr, fmt::format("the file {} cannot be looked at: {}", path, StringUtils::get_errno_string())};
    }
    std::unique_ptr<UnixSocketFile> file(new UnixSocketFile(path, std::move(place.directory), place.name, std::move(made), found.st_dev, found.st_ino));
    if (::listen(file->descriptor(), connections_waiting) == -1) {
        return {nullptr, fmt::format("the socket at {} cannot listen: {}", path, StringUtils::get_errno_string())};
    }
    return {std::move(file), ""};
}

std::tuple<FileDescriptor, std::string> UnixSocketFile::accept() const {
    while (true) {
        FileDescriptor taken(accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
        if (taken.is_open()) {
            return {std::move(taken), ""};
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return {FileDescriptor(), ""};
        }
        // A connection that the other program has closed already is passed over, and the next one tried.
        if (errno != EINTR && errno != ECONNABORTED) {
            return {FileDescriptor(), fmt::format("a connection at {} could not be taken: {}", path_, StringUtils::get_errno_string())};
        }
    }
}

std::tuple<FileDescriptor, std::string> UnixSocketFile::connect(const std::string& path) {
    const auto [place, fault] = open_place(path);
    if (!fault.empty()) {
        return {FileDescriptor(), fault};
    }
    FileDescriptor made = make_socket();
    if (!made.is_open()) {
        return {FileDescriptor(), fmt::format("no socket could be made: {}", StringUtils::get_errno_string())};
    }
    const int error = connect_to(made, place);
    if (error != 0) {
        return {FileDescriptor(), fmt::format("no connection could be made to {}: {}", path, std::strerror(error))};
    }
    return {std::move(made), ""};
}

} // namespaces
