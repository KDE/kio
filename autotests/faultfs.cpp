/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

// A FUSE filesystem for the tests: it serves a folder and delays or fails some of the reads and
// writes, as a control file lists them. Usage: faultfs <folder> <control file> <mount point> [cache]
// With cache, the kernel keeps names and attributes, which is right only when nothing changes the
// folder behind the mount.

#define FUSE_USE_VERSION 31
#include <fuse.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif
#include <unistd.h>

namespace
{

// The control file holds one fault a line, by file name, "*" for every file:
//   delay_read <name> <ms>, delay_write <name> <ms>, fail_read <name> <errno>,
//   fail_write <name> <errno>, short_read <name>, short_write <name>,
//   no_dot_entries: a listing has no "." and "..", as with some FUSE filesystems,
//   list_as <name> <listed name>: a listing shows the entry under the other name, which can be
//   longer than any local filesystem allows, as on CIFS,
//   fail_stat_listed_dir <name> <errno>: once its listing is read, the stat of the folder fails
//   until it is closed. The stat of opendir() itself, before the listing, works.
// A short read or write moves half of the bytes asked for, every other request on a file.
struct Faults {
    std::map<std::string, int> readDelays;
    std::map<std::string, int> writeDelays;
    std::map<std::string, int> readErrors;
    std::map<std::string, int> writeErrors;
    std::set<std::string> shortReads;
    std::set<std::string> shortWrites;
    bool noDotEntries = false;
    std::map<std::string, std::string> listedNames;
    std::map<std::string, int> listedDirStatErrors;
};

int s_folder = -1;
bool s_cache = false;
std::string s_folderPath; // with a trailing slash, for the calls that take no folder descriptor
std::string s_control;
std::mutex s_mutex;
Faults s_faults;
std::set<uint64_t> s_shortenedLast; // the files whose last request was short
std::set<std::string> s_listedDirs; // the open folders whose listing was read, by path

// Read again at each open, so a test sets the faults before it starts a copy.
void loadFaults()
{
    Faults faults;
    std::ifstream in(s_control);
    std::string word;
    while (in >> word) {
        std::string name;
        int value = 0;
        if (word == "delay_read" && in >> name >> value) {
            faults.readDelays[name] = value;
        } else if (word == "delay_write" && in >> name >> value) {
            faults.writeDelays[name] = value;
        } else if (word == "fail_read" && in >> name >> value) {
            faults.readErrors[name] = value;
        } else if (word == "fail_write" && in >> name >> value) {
            faults.writeErrors[name] = value;
        } else if (word == "no_dot_entries") {
            faults.noDotEntries = true;
        } else if (word == "list_as" && in >> name >> word) {
            faults.listedNames[name] = word;
        } else if (word == "fail_stat_listed_dir" && in >> name >> value) {
            faults.listedDirStatErrors[name] = value;
        } else if (word == "short_read" && in >> name) {
            faults.shortReads.insert(name);
        } else if (word == "short_write" && in >> name) {
            faults.shortWrites.insert(name);
        }
    }
    std::lock_guard lock(s_mutex);
    s_faults = faults;
}

std::string relative(const char *path)
{
    return path[1] == '\0' ? std::string(".") : std::string(path + 1);
}

// With hard_remove, a file deleted while it is open has no path: its operations get nullptr.
std::string fileName(const char *path)
{
    if (!path) {
        return {};
    }
    const char *slash = std::strrchr(path, '/');
    return slash ? slash + 1 : path;
}

template<typename T>
const T *find(const std::map<std::string, T> &map, const std::string &name)
{
    auto it = map.find(name);
    if (it == map.end()) {
        it = map.find("*");
    }
    return it == map.end() ? nullptr : &it->second;
}

bool contains(const std::set<std::string> &set, const std::string &name)
{
    return set.count(name) || set.count("*");
}

int result(int ret)
{
    return ret < 0 ? -errno : ret;
}

void *faultInit(struct fuse_conn_info *, struct fuse_config *config)
{
    // Every read and write reaches this process, with the size that the caller asked for.
    config->direct_io = 1;
    config->use_ino = 1;
    config->hard_remove = 1;
    const double timeout = s_cache ? 60 : 0;
    config->attr_timeout = timeout;
    config->entry_timeout = timeout;
    config->negative_timeout = timeout;
    return nullptr;
}

int faultGetattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    {
        std::lock_guard lock(s_mutex);
        if (path && s_listedDirs.count(path)) {
            if (const int *err = find(s_faults.listedDirStatErrors, fileName(path))) {
                return -*err;
            }
        }
    }
    if (fi) {
        return result(::fstat(int(fi->fh), st));
    }
    return result(::fstatat(s_folder, relative(path).c_str(), st, AT_SYMLINK_NOFOLLOW));
}

int faultAccess(const char *path, int mask)
{
    return result(::faccessat(s_folder, relative(path).c_str(), mask, 0));
}

int faultReadlink(const char *path, char *buf, size_t size)
{
    const ssize_t n = ::readlinkat(s_folder, relative(path).c_str(), buf, size - 1);
    if (n < 0) {
        return -errno;
    }
    buf[n] = '\0';
    return 0;
}

int faultReaddir(const char *path, void *buf, fuse_fill_dir_t filler, off_t, struct fuse_file_info *, enum fuse_readdir_flags)
{
    const int fd = ::openat(s_folder, relative(path).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    DIR *dir = ::fdopendir(fd);
    if (!dir) {
        const int err = errno;
        ::close(fd);
        return -err;
    }
    Faults faults;
    {
        std::lock_guard lock(s_mutex);
        faults = s_faults;
        if (path) {
            s_listedDirs.insert(path);
        }
    }
    while (struct dirent *entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (faults.noDotEntries && (name == "." || name == "..")) {
            continue;
        }
        const auto listed = faults.listedNames.find(name);
        if (filler(buf, listed == faults.listedNames.end() ? name.c_str() : listed->second.c_str(), nullptr, 0, fuse_fill_dir_flags(0))) {
            break;
        }
    }
    ::closedir(dir);
    return 0;
}

int faultMkdir(const char *path, mode_t mode)
{
    return result(::mkdirat(s_folder, relative(path).c_str(), mode));
}

int faultOpendir(const char *path, struct fuse_file_info *)
{
    loadFaults();
    const int fd = ::openat(s_folder, relative(path).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    ::close(fd);
    return 0;
}

int faultReleasedir(const char *path, struct fuse_file_info *)
{
    std::lock_guard lock(s_mutex);
    if (path) {
        s_listedDirs.erase(path);
    }
    return 0;
}

int faultMknod(const char *path, mode_t mode, dev_t rdev)
{
    return result(::mknodat(s_folder, relative(path).c_str(), mode, rdev));
}

int faultUnlink(const char *path)
{
    return result(::unlinkat(s_folder, relative(path).c_str(), 0));
}

int faultRmdir(const char *path)
{
    return result(::unlinkat(s_folder, relative(path).c_str(), AT_REMOVEDIR));
}

int faultSymlink(const char *target, const char *path)
{
    return result(::symlinkat(target, s_folder, relative(path).c_str()));
}

int faultRename(const char *from, const char *to, unsigned int flags)
{
#ifdef __linux__
    return result(::renameat2(s_folder, relative(from).c_str(), s_folder, relative(to).c_str(), flags));
#else
    if (flags != 0) {
        return -EINVAL;
    }
    return result(::renameat(s_folder, relative(from).c_str(), s_folder, relative(to).c_str()));
#endif
}

int faultLink(const char *from, const char *to)
{
    return result(::linkat(s_folder, relative(from).c_str(), s_folder, relative(to).c_str(), 0));
}

int faultChmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    if (fi) {
        return result(::fchmod(int(fi->fh), mode));
    }
    return result(::fchmodat(s_folder, relative(path).c_str(), mode, 0));
}

int faultChown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    if (fi) {
        return result(::fchown(int(fi->fh), uid, gid));
    }
    return result(::fchownat(s_folder, relative(path).c_str(), uid, gid, AT_SYMLINK_NOFOLLOW));
}

int faultTruncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    if (fi) {
        return result(::ftruncate(int(fi->fh), size));
    }
    const int fd = ::openat(s_folder, relative(path).c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    const int ret = result(::ftruncate(fd, size));
    ::close(fd);
    return ret;
}

int faultUtimens(const char *path, const struct timespec times[2], struct fuse_file_info *fi)
{
    if (fi) {
        return result(::futimens(int(fi->fh), times));
    }
    return result(::utimensat(s_folder, relative(path).c_str(), times, AT_SYMLINK_NOFOLLOW));
}

int faultOpen(const char *path, struct fuse_file_info *fi)
{
    loadFaults();
    const int fd = ::openat(s_folder, relative(path).c_str(), fi->flags | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    fi->fh = uint64_t(fd);
    return 0;
}

int faultCreate(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    loadFaults();
    const int fd = ::openat(s_folder, relative(path).c_str(), fi->flags | O_CREAT | O_CLOEXEC, mode);
    if (fd < 0) {
        return -errno;
    }
    fi->fh = uint64_t(fd);
    return 0;
}

int faultRead(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi)
{
    const std::string name = fileName(path);
    int delayMs = 0;
    int error = 0;
    bool shortRead = false;
    {
        std::lock_guard lock(s_mutex);
        if (const int *delay = find(s_faults.readDelays, name)) {
            delayMs = *delay;
        }
        if (const int *err = find(s_faults.readErrors, name)) {
            error = *err;
        }
        if (contains(s_faults.shortReads, name) && !s_shortenedLast.erase(fi->fh)) {
            s_shortenedLast.insert(fi->fh);
            shortRead = true;
        }
    }
    if (delayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
    if (error != 0) {
        return -error;
    }
    if (shortRead && size > 1) {
        size /= 2;
    }
    const ssize_t n = ::pread(int(fi->fh), buf, size, offset);
    return n < 0 ? -errno : int(n);
}

int faultWrite(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi)
{
    const std::string name = fileName(path);
    int delayMs = 0;
    int error = 0;
    bool shortWrite = false;
    {
        std::lock_guard lock(s_mutex);
        if (const int *delay = find(s_faults.writeDelays, name)) {
            delayMs = *delay;
        }
        if (const int *err = find(s_faults.writeErrors, name)) {
            error = *err;
        }
        if (contains(s_faults.shortWrites, name) && !s_shortenedLast.erase(fi->fh)) {
            s_shortenedLast.insert(fi->fh);
            shortWrite = true;
        }
    }
    if (delayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
    if (error != 0) {
        return -error;
    }
    if (shortWrite && size > 1) {
        size /= 2;
    }
    const ssize_t n = ::pwrite(int(fi->fh), buf, size, offset);
    return n < 0 ? -errno : int(n);
}

#ifdef __linux__
int faultSetxattr(const char *path, const char *name, const char *value, size_t size, int flags)
{
    return result(::lsetxattr((s_folderPath + relative(path)).c_str(), name, value, size, flags));
}

int faultGetxattr(const char *path, const char *name, char *value, size_t size)
{
    const ssize_t n = ::lgetxattr((s_folderPath + relative(path)).c_str(), name, value, size);
    return n < 0 ? -errno : int(n);
}

int faultListxattr(const char *path, char *list, size_t size)
{
    const ssize_t n = ::llistxattr((s_folderPath + relative(path)).c_str(), list, size);
    return n < 0 ? -errno : int(n);
}

int faultRemovexattr(const char *path, const char *name)
{
    return result(::lremovexattr((s_folderPath + relative(path)).c_str(), name));
}
#endif

int faultStatfs(const char *, struct statvfs *st)
{
    return result(::fstatvfs(s_folder, st));
}

int faultFlush(const char *, struct fuse_file_info *)
{
    return 0;
}

int faultRelease(const char *, struct fuse_file_info *fi)
{
    {
        std::lock_guard lock(s_mutex);
        s_shortenedLast.erase(fi->fh);
    }
    ::close(int(fi->fh));
    return 0;
}

int faultFsync(const char *, int datasync, struct fuse_file_info *fi)
{
    return result(datasync ? ::fdatasync(int(fi->fh)) : ::fsync(int(fi->fh)));
}

int faultFallocate(const char *, int mode, off_t offset, off_t length, struct fuse_file_info *fi)
{
#ifdef __linux__
    return result(::fallocate(int(fi->fh), mode, offset, length));
#else
    if (mode != 0) {
        return -EOPNOTSUPP;
    }
    return -::posix_fallocate(int(fi->fh), offset, length);
#endif
}

} // namespace

int main(int argc, char *argv[])
{
    if (argc < 4 || argc > 5 || (argc == 5 && std::strcmp(argv[4], "cache") != 0)) {
        fprintf(stderr, "Usage: %s <folder> <control file> <mount point> [cache]\n", argv[0]);
        return 2;
    }
    s_folder = ::open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (s_folder < 0) {
        perror(argv[1]);
        return 1;
    }
    s_folderPath = std::string(argv[1]) + '/';
    s_control = argv[2];
    s_cache = argc == 5;
    umask(0);

    struct fuse_operations ops = {};
    ops.init = faultInit;
    ops.getattr = faultGetattr;
    ops.access = faultAccess;
    ops.readlink = faultReadlink;
    ops.opendir = faultOpendir;
    ops.readdir = faultReaddir;
    ops.releasedir = faultReleasedir;
    ops.mknod = faultMknod;
    ops.mkdir = faultMkdir;
    ops.unlink = faultUnlink;
    ops.rmdir = faultRmdir;
    ops.symlink = faultSymlink;
    ops.rename = faultRename;
    ops.link = faultLink;
    ops.chmod = faultChmod;
    ops.chown = faultChown;
    ops.truncate = faultTruncate;
    ops.utimens = faultUtimens;
    ops.open = faultOpen;
    ops.create = faultCreate;
    ops.read = faultRead;
    ops.write = faultWrite;
#ifdef __linux__
    ops.setxattr = faultSetxattr;
    ops.getxattr = faultGetxattr;
    ops.listxattr = faultListxattr;
    ops.removexattr = faultRemovexattr;
#endif
    ops.statfs = faultStatfs;
    ops.flush = faultFlush;
    ops.release = faultRelease;
    ops.fsync = faultFsync;
    ops.fallocate = faultFallocate;

    // On Linux the type is fuse.faultfs, not from /dev: KMountPoint counts it as remote storage.
#ifdef __linux__
    // fusermount3 unmounts it if this process dies.
    char options[] = "fsname=faultfs,subtype=faultfs,auto_unmount";
#else
    char options[] = "fsname=faultfs,subtype=faultfs";
#endif
    char foreground[] = "-f";
    char optionFlag[] = "-o";
    char *fuseArgv[] = {argv[0], argv[3], foreground, optionFlag, options, nullptr};
    return fuse_main(5, fuseArgv, &ops, nullptr);
}
