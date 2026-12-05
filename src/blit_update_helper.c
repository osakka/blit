#define _GNU_SOURCE 1
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <sys/select.h>

#include "blit_release_signature.h"

#ifndef UPDATE_SOCKET
#define UPDATE_SOCKET "/run/blit/update.sock"
#endif
#ifndef UPDATE_RUNTIME_DIR
#define UPDATE_RUNTIME_DIR "/run/blit"
#endif
#ifndef UPDATE_STAGING_DIR
#define UPDATE_STAGING_DIR "/var/lib/blit/updates"
#endif
/* SR-10: the helper installs its own copy of each staged package, made
   before any check, in a directory only it can write. Not under
   /var/lib/blit: under the unprivileged profile that is the server's own
   (StateDirectory=blit), and the staging directory is group-writable. */
#ifndef UPDATE_PRIVATE_DIR
#define UPDATE_PRIVATE_DIR "/var/lib/blit-update-helper"
#endif
/* Security review SR-2 (Gitea #184): the public halves of Blit's release
   keys, one *.pub file each (src/blit_release_signature.h). The package
   installs them; a release adds the next key before it signs with it, and
   removing a file revokes that key. */
#ifndef UPDATE_KEYS_DIR
#define UPDATE_KEYS_DIR "/usr/lib/blit/release-keys"
#endif
/* The oldest release this helper installs, signed or not: the first one
   whose helper verifies signatures. Below it, a signed package would put
   back a helper that installs anything, so a rollback that far is root's
   own dpkg (docs/security-review-2026-11.md, the runbook). A later release
   may raise it, to keep a fixed hole from being installed again. */
#ifndef UPDATE_OLDEST_RELEASE
#define UPDATE_OLDEST_RELEASE "0.3.133"
#endif
/* Gitea #205: the pair an upgrade replaced is kept, and the server the
   upgrade installed must say it is up (READY) within this many seconds,
   or the helper installs the kept pair again. Longer than a crash-looping
   unit takes to fail at its start limit (StartLimitBurst=3 with
   RestartSec=10s), and than update-live.sh waits for the new version. */
#ifndef UPDATE_WATCH_SECONDS
#define UPDATE_WATCH_SECONDS 180
#endif
/* The installed pair ("kept"), the one an upgrade replaced ("previous"),
   and the armed watch, all in the private directory; the marker in the
   runtime directory is what tells a starting server to say READY. */
#define UPDATE_KEPT_DIR UPDATE_PRIVATE_DIR "/kept"
#define UPDATE_PREVIOUS_DIR UPDATE_PRIVATE_DIR "/previous"
#define UPDATE_WATCH_FILE UPDATE_PRIVATE_DIR "/watch"
#define UPDATE_WATCH_MARKER UPDATE_RUNTIME_DIR "/update-watch"
#define COMMAND_DETAIL_CAPACITY 384
/* SR-12: every command is bounded. dpkg --install gets ten minutes, far
   longer than any real install; the rest are quick. The server's own wait
   (BLIT_UPDATE_INSTALL_TIMEOUT_US) is longer than all of them together. */
#define UPDATE_COMMAND_SECONDS 30
#ifndef UPDATE_INSTALL_SECONDS
#define UPDATE_INSTALL_SECONDS 600
#endif
/* The server takes at most 64 MiB for the whole upload. */
#define UPDATE_MAX_PACKAGE_BYTES (64L * 1024 * 1024)

static void safe_detail(char *detail)
{
    size_t i;
    for (i = 0; detail[i] != '\0'; ++i) {
        unsigned char byte = (unsigned char)detail[i];
        if (!((byte >= 'a' && byte <= 'z') ||
              (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') ||
              byte == ' ' || byte == '.' || byte == ',' || byte == ':' ||
              byte == ';' || byte == '_' || byte == '/' || byte == '-' ||
              byte == '(' || byte == ')' || byte == '=' ||
              byte == '+' || byte == '~'))
            detail[i] = ' ';
    }
}

static int run_command_bounded(const char *command, char *const arguments[],
                       char *detail, size_t detail_capacity, int timeout_seconds)
{
    int pipe_fds[2];
    pid_t child;
    int status;
    size_t used = 0;
    char buffer[128];
    ssize_t count;
    struct timespec started, now;
    int reaped = 0;
    int cut = 0;

    if (pipe(pipe_fds) < 0) {
        snprintf(detail, detail_capacity, "cannot create diagnostic pipe");
        return 0;
    }
    child = fork();
    if (child < 0) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        snprintf(detail, detail_capacity, "cannot fork update command");
        return 0;
    }
    if (child == 0) {
        setpgid(0, 0);
        close(pipe_fds[0]);
        if (dup2(pipe_fds[1], STDOUT_FILENO) < 0 ||
            dup2(pipe_fds[1], STDERR_FILENO) < 0)
            _exit(127);
        close(pipe_fds[1]);
        execv(command, arguments);
        dprintf(STDERR_FILENO, "exec failed errno=%d", errno);
        _exit(127);
    }
    setpgid(child, child);
    close(pipe_fds[1]);
    clock_gettime(CLOCK_MONOTONIC, &started);
    for (;;) {
        fd_set readable;
        struct timeval delay = {0, 100000};
        int ready;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - started.tv_sec >= timeout_seconds) goto timed_out;
        FD_ZERO(&readable); FD_SET(pipe_fds[0], &readable);
        ready = select(pipe_fds[0] + 1, &readable, NULL, NULL, &delay);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) { if (ready < 0) break; continue; }
        count = read(pipe_fds[0], buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        /* SR-21: keep the last bytes, not the first. dpkg ends with its
           error ("... post-installation script subprocess returned error
           exit status 1"); it starts with "(Reading database ...". */
        {
            size_t copy = (size_t)count, room = detail_capacity - 1;
            const char *from = buffer;
            if (copy >= room) {
                cut = used > 0 || copy > room;
                from += copy - room;
                copy = room;
                used = 0;
            } else if (used + copy > room) {
                size_t drop = used + copy - room;
                memmove(detail, detail + drop, used - drop);
                used -= drop;
                cut = 1;
            }
            memcpy(detail + used, from, copy);
            used += copy;
        }
    }
    for (;;) {
        pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) { reaped = 1; break; }
        if (result < 0 && errno != EINTR) break;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - started.tv_sec >= timeout_seconds) goto timed_out;
        usleep(10000);
    }
    close(pipe_fds[0]);
    if ((!reaped && waitpid(child, &status, 0) != child) || !WIFEXITED(status)) {
        snprintf(detail, detail_capacity, "update command did not exit normally");
        return 0;
    }
    detail[used] = '\0';
    safe_detail(detail);
    if (cut && used > 3)
        memcpy(detail, "...", 3);
    while (used > 0 && detail[used - 1] == ' ')
        detail[--used] = '\0';
    if (WEXITSTATUS(status) != 0) {
        if (used == 0)
            snprintf(detail, detail_capacity, "exit status %d", WEXITSTATUS(status));
        return 0;
    }
    return 1;
timed_out:
    kill(-child, SIGKILL);
    close(pipe_fds[0]);
    /* Userspace command failures are bounded. A kernel D-state task is not
       promised recoverable; do not block this helper waiting for one. */
    for (status = 0; status < 100; ++status) {
        pid_t result = waitpid(child, NULL, WNOHANG);
        if (result == child || (result < 0 && errno == ECHILD)) break;
        usleep(10000);
    }
    snprintf(detail, detail_capacity,
             "%s did not finish within %d s and was stopped", arguments[0],
             timeout_seconds);
    return 0;
}
static int run_command(const char *command, char *const arguments[],
                       char *detail, size_t detail_capacity)
{
    return run_command_bounded(command, arguments, detail, detail_capacity,
                               UPDATE_COMMAND_SECONDS);
}

/* ADR 0232: an update installs blit together with every installed package
   that pins blit's version -- today blit-compositor, which depends on
   blit (= its own version). This helper is the one place that rule lives. */
#define UPDATE_MAX_PACKAGES 2

typedef struct {
    char path[256];             /* the staged file, as the server named it */
    char copy[256];             /* the helper's own copy: what it checks and installs */
    char sha256[65];
    char name[64];
    char version[128];
} UpdatePackage;

static int package_field(const char *path, const char *field,
                         char *out, size_t capacity)
{
    char detail[COMMAND_DETAIL_CAPACITY];
    if (!run_command("/usr/bin/dpkg-deb", (char *const[]){
            (char *)"dpkg-deb", (char *)"--field", (char *)path,
            (char *)field, NULL}, detail, sizeof(detail)) ||
        detail[0] == '\0' || strchr(detail, ' ') != NULL ||
        strlen(detail) >= capacity)
        return 0;
    snprintf(out, capacity, "%s", detail);
    return 1;
}

static int sha256_matches(const char *path, const char *expected)
{
    char detail[COMMAND_DETAIL_CAPACITY];
    return run_command("/usr/bin/sha256sum", (char *const[]){
            (char *)"sha256sum", (char *)path, NULL},
            detail, sizeof(detail)) &&
        strlen(expected) == 64 && strncmp(detail, expected, 64) == 0;
}

/* Present: dpkg knows the package in any state that has its files or its
   dependency on blit -- everything but not-installed and config-files. */
static int package_present(const char *name)
{
    char detail[COMMAND_DETAIL_CAPACITY];
    if (!run_command("/usr/bin/dpkg-query", (char *const[]){
            (char *)"dpkg-query", (char *)"--show",
            (char *)"--showformat=${db:Status-Status}", (char *)name, NULL},
            detail, sizeof(detail)))
        return 0;
    return detail[0] != '\0' && strcmp(detail, "not-installed") != 0 &&
        strcmp(detail, "config-files") != 0;
}

static int installed_version(const char *name, char *out, size_t capacity)
{
    char detail[COMMAND_DETAIL_CAPACITY];
    if (!run_command("/usr/bin/dpkg-query", (char *const[]){
            (char *)"dpkg-query", (char *)"--show",
            (char *)"--showformat=${Version}", (char *)name, NULL},
            detail, sizeof(detail)) ||
        detail[0] == '\0' || strchr(detail, ' ') != NULL ||
        strlen(detail) >= capacity)
        return 0;
    memcpy(out, detail, strlen(detail) + 1);
    return 1;
}

static int version_lower(const char *version, const char *than)
{
    char detail[COMMAND_DETAIL_CAPACITY];
    return run_command("/usr/bin/dpkg", (char *const[]){
            (char *)"dpkg", (char *)"--compare-versions", (char *)version,
            (char *)"lt", (char *)than, NULL}, detail, sizeof(detail));
}

/* The private directory exists, is a directory (not a link), is the
   helper's, and no one else may enter it. Whatever is in it is a copy an
   earlier request left behind (requests are served one at a time), so it
   goes. */
static int private_directory_ready(void)
{
    struct stat status;
    DIR *directory;
    struct dirent *entry;
    if (mkdir(UPDATE_PRIVATE_DIR, 0700) < 0 && errno != EEXIST) return 0;
    if (lstat(UPDATE_PRIVATE_DIR, &status) < 0 || !S_ISDIR(status.st_mode) ||
        status.st_uid != geteuid() || (status.st_mode & 077) != 0)
        return 0;
    directory = opendir(UPDATE_PRIVATE_DIR);
    if (directory == NULL) return 0;
    while ((entry = readdir(directory)) != NULL)
        if (strncmp(entry->d_name, "update-", 7) == 0)
            unlinkat(dirfd(directory), entry->d_name, 0);
    closedir(directory);
    return 1;
}

/* SR-10: one open of the staged file, never through a link, copied into
   the private directory. Every check and the install use the copy, so
   what is installed is exactly what was checked, whatever happens to the
   staged file afterwards. */
static int copy_staged(UpdatePackage *package)
{
    struct stat status;
    char buffer[65536];
    ssize_t count;
    long total = 0;
    int in, out;
    package->copy[0] = '\0';
    in = open(package->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (in < 0) return 0;
    if (fstat(in, &status) < 0 || !S_ISREG(status.st_mode) ||
        status.st_size > UPDATE_MAX_PACKAGE_BYTES) {
        close(in);
        return 0;
    }
    snprintf(package->copy, sizeof(package->copy), "%s/update-XXXXXX",
             UPDATE_PRIVATE_DIR);
    out = mkostemp(package->copy, O_CLOEXEC);
    if (out < 0) {
        package->copy[0] = '\0';
        close(in);
        return 0;
    }
    for (;;) {
        count = read(in, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        total += count;
        if (total > UPDATE_MAX_PACKAGE_BYTES ||
            write(out, buffer, (size_t)count) != count) {
            count = -1;
            break;
        }
    }
    close(in);
    if (close(out) < 0 || count < 0) {
        unlink(package->copy);
        package->copy[0] = '\0';
        return 0;
    }
    return 1;
}

/* SR-2: the update is the release its signature names. The statement is
   rebuilt from what the update carries -- every package, the compositor
   too on a host that does not have it, so one signature serves every host
   -- and must verify under one of the installed release keys. */
static int signature_verified(const UpdatePackage *packages, int blit,
                              int compositor, const char *signature_hex,
                              char *detail, size_t detail_capacity)
{
    char statement[BLIT_RELEASE_STATEMENT_CAPACITY];
    char matched[256];
    uint8_t signature[64];
    size_t length;
    int keys = 0;
    if (signature_hex[0] == '\0') {
        snprintf(detail, detail_capacity,
                 "the update is not signed: a release's packages come with its "
                 "signature (X-Blit-Signature)");
        return 0;
    }
    if (!blit_release_signature_parse(signature_hex, signature)) {
        snprintf(detail, detail_capacity,
                 "the signature is not 128 lowercase hex digits");
        return 0;
    }
    length = blit_release_statement(statement, sizeof(statement),
        packages[blit].version, packages[blit].sha256,
        compositor >= 0 ? packages[compositor].version : NULL,
        compositor >= 0 ? packages[compositor].sha256 : NULL);
    if (length == 0) {
        snprintf(detail, detail_capacity, "package identity check failed");
        return 0;
    }
    if (blit_release_verify_directory(UPDATE_KEYS_DIR, 1, signature, statement,
                                      length, matched, sizeof(matched), &keys))
        return 1;
    if (keys == 0)
        snprintf(detail, detail_capacity,
                 "no release key in " UPDATE_KEYS_DIR "; nothing can be verified");
    else
        snprintf(detail, detail_capacity,
                 "the release signature does not verify: these packages, at "
                 "this version, were not signed by a release key in "
                 UPDATE_KEYS_DIR);
    return 0;
}

/* Only a file the server staged: UPDATE_STAGING_DIR/blit-update-<name>,
   no further directories. The helper is root, and it deletes what it was
   handed, so it must never be handed anything else. */
static int staged_path(const char *path)
{
    static const char prefix[] = UPDATE_STAGING_DIR "/blit-update-";
    const char *name = path + sizeof(prefix) - 1;
    return strncmp(path, prefix, sizeof(prefix) - 1) == 0 &&
        name[0] != '\0' && strchr(name, '/') == NULL;
}

/* Every check an install takes, then the install, on the copies in
   packages[].copy: an update's, or the kept pair a rollback puts back
   (#205), which so takes the same signature, floor and compositor rules
   as anything the helper installs. *blit_out and *compositor_out name
   what was installed (-1: no compositor). */
static int install_checked(UpdatePackage *packages, int count,
                           const char *signature, int *blit_out,
                           int *compositor_out,
                           char *detail, size_t detail_capacity)
{
    char *arguments[4 + UPDATE_MAX_PACKAGES];
    char installed[128];
    int i, blit = -1, compositor = -1, argc = 0;

    for (i = 0; i < count; ++i) {
        UpdatePackage *package = &packages[i];
        if (!sha256_matches(package->copy, package->sha256)) {
            snprintf(detail, detail_capacity, "SHA-256 verification failed");
            return 0;
        }
        if (!package_field(package->copy, "Package", package->name,
                           sizeof(package->name)) ||
            !package_field(package->copy, "Version", package->version,
                           sizeof(package->version))) {
            snprintf(detail, detail_capacity, "package identity check failed");
            return 0;
        }
        if (strcmp(package->name, "blit") == 0 && blit < 0) blit = i;
        else if (strcmp(package->name, "blit-compositor") == 0 && compositor < 0)
            compositor = i;
        else {
            snprintf(detail, detail_capacity, "package identity check failed");
            return 0;
        }
    }
    if (blit < 0) {
        snprintf(detail, detail_capacity, "the update must carry blit");
        return 0;
    }
    if (compositor >= 0 &&
        strcmp(packages[compositor].version, packages[blit].version) != 0) {
        snprintf(detail, detail_capacity,
                 "blit and blit-compositor versions differ");
        return 0;
    }
    if (!signature_verified(packages, blit, compositor, signature, detail,
                            detail_capacity))
        return 0;
    if (version_lower(packages[blit].version, UPDATE_OLDEST_RELEASE "~")) {
        snprintf(detail, detail_capacity,
                 "blit %s is older than " UPDATE_OLDEST_RELEASE
                 ", the oldest release this helper installs; a rollback that "
                 "far is root's own dpkg", packages[blit].version);
        return 0;
    }
    if (package_present("blit-compositor")) {
        if (compositor < 0) {
            snprintf(detail, detail_capacity,
                     "blit-compositor is installed; the update must carry it");
            return 0;
        }
    } else {
        compositor = -1;   /* never add a package the host did not choose */
    }
#ifdef UPDATE_GATE_AFTER_VERIFY
    /* update_pair_gate's build only; tools/build-tcc.sh never defines it.
       The gate's command replaces the staged files here, after every check
       and before the install: the window SR-10 is about. */
    if (system(UPDATE_GATE_AFTER_VERIFY) != 0) {
        snprintf(detail, detail_capacity, "gate hook failed");
        return 0;
    }
#endif
    /* --abort-after=1: dpkg stops at the first package it refuses, so a
       refusal of the first leaves the second as it was.
       Order (SR-13): blit Breaks every blit-compositor newer than itself,
       checked against the compositor installed when blit is unpacked. When
       the installed one is not newer (an update), blit goes first, and
       anything that refuses blit (an old Hibr, a package depending on a
       retired one) leaves the host untouched. When it is newer (a
       rollback), the compositor goes first, to blit's version, and then
       blit's unpack finds it allowed. */
    arguments[argc++] = (char *)"dpkg";
    arguments[argc++] = (char *)"--install";
    arguments[argc++] = (char *)"--abort-after=1";
    if (compositor >= 0 && installed_version("blit-compositor", installed,
                                             sizeof(installed)) &&
        version_lower(packages[blit].version, installed)) {
        arguments[argc++] = packages[compositor].copy;
        arguments[argc++] = packages[blit].copy;
    } else {
        arguments[argc++] = packages[blit].copy;
        if (compositor >= 0) arguments[argc++] = packages[compositor].copy;
    }
    arguments[argc] = NULL;
    *blit_out = blit;
    *compositor_out = compositor;
    return run_command_bounded("/usr/bin/dpkg", arguments, detail,
                               detail_capacity, UPDATE_INSTALL_SECONDS);
}

static int request_update(UpdatePackage *packages, int count,
                          const char *signature, int *blit, int *compositor,
                          char *detail, size_t detail_capacity)
{
    int i;
    for (i = 0; i < count; ++i)
        if (!staged_path(packages[i].path)) {
            snprintf(detail, detail_capacity, "not a staged update package");
            return 0;
        }
    if (!private_directory_ready()) {
        snprintf(detail, detail_capacity,
                 "the helper's private directory " UPDATE_PRIVATE_DIR
                 " is not its own");
        return 0;
    }
    for (i = 0; i < count; ++i)
        if (!copy_staged(&packages[i])) {
            snprintf(detail, detail_capacity,
                     "cannot copy the staged package (not a regular file, or too large)");
            return 0;
        }
    return install_checked(packages, count, signature, blit, compositor,
                           detail, detail_capacity);
}

/* ---- Gitea #205: keep the replaced pair, watch the upgrade, put the pair
   back when the new server never says it is up. ---- */

static void helper_log(const char *message)
{
    fprintf(stderr, "blit-update-helper: %s\n", message);
    fflush(stderr);
}

static int write_small_file(const char *path, const char *text)
{
    char temporary[300];
    int fd;
    size_t length = strlen(text);
    snprintf(temporary, sizeof(temporary), "%s.new", path);
    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    if (write(fd, text, length) != (ssize_t)length || fsync(fd) < 0) {
        close(fd);
        unlink(temporary);
        return 0;
    }
    close(fd);
    if (rename(temporary, path) < 0) {
        unlink(temporary);
        return 0;
    }
    return 1;
}

static int read_small_file(const char *path, char *out, size_t capacity)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t count;
    if (fd < 0) return 0;
    count = read(fd, out, capacity - 1);
    close(fd);
    if (count <= 0) return 0;
    out[count] = '\0';
    while (count > 0 && (out[count - 1] == '\n' || out[count - 1] == ' '))
        out[--count] = '\0';
    return count > 0;
}

static void remove_pair(const char *directory)
{
    static const char *const names[] = {
        "blit.deb", "blit-compositor.deb", "signature", "version", NULL };
    char path[300];
    int i;
    for (i = 0; names[i] != NULL; ++i) {
        snprintf(path, sizeof(path), "%s/%s", directory, names[i]);
        unlink(path);
    }
    rmdir(directory);
}

/* The blit version a kept pair holds, or 0 when there is none. */
static int pair_version(const char *directory, char *out, size_t capacity)
{
    char path[300];
    snprintf(path, sizeof(path), "%s/version", directory);
    return read_small_file(path, out, capacity);
}

/* What was just installed becomes the kept pair: the helper's checked
   copies are moved there (and so are not deleted after the answer). */
static int keep_installed(UpdatePackage *packages, int blit, int compositor,
                          const char *signature)
{
    char path[300];
    remove_pair(UPDATE_KEPT_DIR);
    if (mkdir(UPDATE_KEPT_DIR, 0700) < 0) return 0;
    snprintf(path, sizeof(path), "%s/blit.deb", UPDATE_KEPT_DIR);
    if (rename(packages[blit].copy, path) < 0) goto failed;
    packages[blit].copy[0] = '\0';
    if (compositor >= 0) {
        snprintf(path, sizeof(path), "%s/blit-compositor.deb", UPDATE_KEPT_DIR);
        if (rename(packages[compositor].copy, path) < 0) goto failed;
        packages[compositor].copy[0] = '\0';
    }
    snprintf(path, sizeof(path), "%s/signature", UPDATE_KEPT_DIR);
    if (!write_small_file(path, signature)) goto failed;
    snprintf(path, sizeof(path), "%s/version", UPDATE_KEPT_DIR);
    if (!write_small_file(path, packages[blit].version)) goto failed;
    return 1;
failed:
    remove_pair(UPDATE_KEPT_DIR);
    return 0;
}

static long long watch_deadline;

static void disarm_watch(void)
{
    watch_deadline = 0;
    unlink(UPDATE_WATCH_FILE);
    unlink(UPDATE_WATCH_MARKER);
}

static void arm_marker(void)
{
    int fd = open(UPDATE_WATCH_MARKER, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd >= 0) close(fd);
}

/* After an install: what it replaced is kept only for an upgrade, and only
   when the kept pair is what was installed before it (an apt upgrade in
   between makes it someone else's); only then is the upgrade watched. A
   downgrade or reinstall -- a rollback, anyone's deliberate one -- is
   never watched, so nothing undoes it and nothing loops. */
static void after_install(UpdatePackage *packages, int blit, int compositor,
                          const char *signature, const char *before)
{
    char kept[128], line[300];
    int upgrade = before[0] != '\0' &&
        version_lower(before, packages[blit].version);
    disarm_watch();
    remove_pair(UPDATE_PREVIOUS_DIR);
    if (upgrade && pair_version(UPDATE_KEPT_DIR, kept, sizeof(kept)) &&
        strcmp(kept, before) == 0 &&
        rename(UPDATE_KEPT_DIR, UPDATE_PREVIOUS_DIR) == 0) {
        if (keep_installed(packages, blit, compositor, signature)) {
            snprintf(line, sizeof(line), "%s %lld\n", packages[blit].version,
                     (long long)time(NULL) + UPDATE_WATCH_SECONDS);
            if (write_small_file(UPDATE_WATCH_FILE, line)) {
                arm_marker();
                snprintf(line, sizeof(line),
                         "watching %s for %d s; %s is kept to put back",
                         packages[blit].version, UPDATE_WATCH_SECONDS, before);
                helper_log(line);
            }
        }
        return;
    }
    remove_pair(UPDATE_KEPT_DIR);
    if (!keep_installed(packages, blit, compositor, signature))
        helper_log("could not keep the installed pair; the next upgrade cannot be put back");
    else if (upgrade) {
        snprintf(line, sizeof(line),
                 "%s installed; nothing kept of %s (not installed by this helper), so it is not watched",
                 packages[blit].version, before);
        helper_log(line);
    }
}

static int sha256_of(const char *path, char *out)
{
    char detail[COMMAND_DETAIL_CAPACITY];
    if (!run_command("/usr/bin/sha256sum", (char *const[]){
            (char *)"sha256sum", (char *)path, NULL}, detail, sizeof(detail)) ||
        strlen(detail) < 64)
        return 0;
    memcpy(out, detail, 64);
    out[64] = '\0';
    return 1;
}

static void restart_blit(void)
{
    char detail[COMMAND_DETAIL_CAPACITY];
    (void)run_command("/usr/bin/systemctl",
        (char *const[]){(char *)"systemctl", (char *)"daemon-reload", NULL},
        detail, sizeof(detail));
    /* A unit failed at its start limit is restarted only after this. */
    (void)run_command("/usr/bin/systemctl",
        (char *const[]){(char *)"systemctl", (char *)"reset-failed",
                         (char *)"blit.service", NULL}, detail, sizeof(detail));
    (void)run_command("/usr/bin/systemctl",
        (char *const[]){(char *)"systemctl", (char *)"restart",
                         (char *)"--no-block", (char *)"blit.service", NULL},
        detail, sizeof(detail));
}

/* The watched server never said it was up: put the previous pair back,
   once, through every check an install takes. Never watched itself. */
static void roll_back(const char *watched)
{
    UpdatePackage packages[UPDATE_MAX_PACKAGES];
    char signature[BLIT_RELEASE_SIGNATURE_HEX + 2], installed[128];
    char detail[COMMAND_DETAIL_CAPACITY], line[COMMAND_DETAIL_CAPACITY + 200];
    struct stat status;
    int count = 0, blit = -1, compositor = -1;

    disarm_watch();
    if (!installed_version("blit", installed, sizeof(installed)) ||
        strcmp(installed, watched) != 0) {
        snprintf(line, sizeof(line),
                 "%s did not say it was up, but blit %s is installed now; nothing put back",
                 watched, installed);
        helper_log(line);
        remove_pair(UPDATE_PREVIOUS_DIR);
        return;
    }
    memset(packages, 0, sizeof(packages));
    snprintf(packages[count].copy, sizeof(packages[count].copy),
             "%s/blit.deb", UPDATE_PREVIOUS_DIR);
    ++count;
    snprintf(packages[count].copy, sizeof(packages[count].copy),
             "%s/blit-compositor.deb", UPDATE_PREVIOUS_DIR);
    if (lstat(packages[count].copy, &status) == 0 && S_ISREG(status.st_mode))
        ++count;
    {
        char path[300];
        snprintf(path, sizeof(path), "%s/signature", UPDATE_PREVIOUS_DIR);
        if (!read_small_file(path, signature, sizeof(signature)))
            signature[0] = '\0';
    }
    for (int i = 0; i < count; ++i)
        if (!sha256_of(packages[i].copy, packages[i].sha256)) {
            snprintf(line, sizeof(line),
                     "%s did not say it was up within %d s; nothing kept to put back",
                     watched, UPDATE_WATCH_SECONDS);
            helper_log(line);
            return;
        }
    if (!install_checked(packages, count, signature, &blit, &compositor,
                         detail, sizeof(detail))) {
        snprintf(line, sizeof(line),
                 "%s did not say it was up within %d s; putting back the kept pair failed: %s",
                 watched, UPDATE_WATCH_SECONDS, detail);
        helper_log(line);
        restart_blit();
        return;
    }
    snprintf(line, sizeof(line),
             "%s did not say it was up within %d s; put back %s", watched,
             UPDATE_WATCH_SECONDS, packages[blit].version);
    helper_log(line);
    /* The pair put back is the installed one now. */
    remove_pair(UPDATE_KEPT_DIR);
    if (rename(UPDATE_PREVIOUS_DIR, UPDATE_KEPT_DIR) < 0)
        remove_pair(UPDATE_PREVIOUS_DIR);
    restart_blit();
}

/* An armed watch, from this helper or one before it (a restart, a reboot):
   the version it waits for and when it gives up. A restarted helper gives
   the server a full window again, since it cannot know how long the box
   was down. */

static int watch_armed(char *version, size_t capacity, long long *deadline)
{
    char line[200], *space;
    long long recorded, fresh = (long long)time(NULL) + UPDATE_WATCH_SECONDS;
    if (!read_small_file(UPDATE_WATCH_FILE, line, sizeof(line))) {
        watch_deadline = 0;
        return 0;
    }
    space = strchr(line, ' ');
    if (space == NULL || (size_t)(space - line) >= capacity) {
        disarm_watch();
        return 0;
    }
    memcpy(version, line, (size_t)(space - line));
    version[space - line] = '\0';
    recorded = atoll(space + 1);
    if (watch_deadline == 0)
        watch_deadline = recorded > fresh ? recorded : fresh;
    *deadline = watch_deadline;
    arm_marker();
    return 1;
}

static int read_line(int fd, char *line, size_t capacity)
{
    size_t used = 0;
    struct timespec started, now;
    clock_gettime(CLOCK_MONOTONIC, &started);
    while (used + 1 < capacity) {
        char byte;
        ssize_t count = read(fd, &byte, 1);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - started.tv_sec >= 3) return 0;
        if (count <= 0) return 0;
        line[used++] = byte;
        if (byte == '\n') break;
    }
    line[used] = '\0';
    return used > 0 && line[used - 1] == '\n';
}

/* UPDATE <path> <sha256> [<path> <sha256>] [SIGNATURE <hex>]: the number
   of packages, or 0 when the line is not that. Every field is taken whole
   or the line is refused; nothing is cut to fit. SIGNATURE is empty when
   the line has none (the update is then refused, unsigned), and "-" when
   it is not 128 characters. */
static int parse_request(char *line, UpdatePackage *packages, char *signature)
{
    char *fields[8];
    char *cursor = line, *save = NULL;
    int count = 0, i, packages_count;
    signature[0] = '\0';
    while (count < 8 && (fields[count] = strtok_r(cursor, " \n", &save)) != NULL) {
        cursor = NULL;
        ++count;
    }
    if (count == 8 || count < 3 || strcmp(fields[0], "UPDATE") != 0)
        return 0;
    if (count >= 5 && strcmp(fields[count - 2], "SIGNATURE") == 0) {
        /* A signature of the wrong length is kept as one that cannot
           parse: the update is refused for it, by name, and its staged
           files are still removed. */
        if (strlen(fields[count - 1]) == BLIT_RELEASE_SIGNATURE_HEX)
            memcpy(signature, fields[count - 1], BLIT_RELEASE_SIGNATURE_HEX + 1);
        else
            memcpy(signature, "-", 2);
        count -= 2;
    }
    packages_count = (count - 1) / 2;
    if ((count - 1) % 2 != 0 || packages_count < 1 ||
        packages_count > UPDATE_MAX_PACKAGES)
        return 0;
    for (i = 0; i < packages_count; ++i) {
        const char *path = fields[1 + 2 * i], *sha256 = fields[2 + 2 * i];
        if (strlen(path) >= sizeof(packages[i].path) || strlen(sha256) != 64)
            return 0;
        memcpy(packages[i].path, path, strlen(path) + 1);
        memcpy(packages[i].sha256, sha256, 65);
    }
    return packages_count;
}

int main(int argc, char **argv)
{
    struct sockaddr_un address;
    int server_fd;
    signal(SIGPIPE, SIG_IGN);
    (void)argv;
    if (argc != 1) return 2;
    mkdir(UPDATE_RUNTIME_DIR, 0755);
    unlink(UPDATE_SOCKET);
    server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd < 0) return 1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", UPDATE_SOCKET);
    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        chmod(UPDATE_SOCKET, 0660) < 0 || listen(server_fd, 4) < 0)
        return 1;
    for (;;) {
        int client_fd;
        char line[1024];
        UpdatePackage packages[UPDATE_MAX_PACKAGES];
        char signature[BLIT_RELEASE_SIGNATURE_HEX + 1];
        char before[128];
        int count, blit = -1, compositor = -1;
        char detail[COMMAND_DETAIL_CAPACITY];
        int updated = 0;
        struct timeval socket_timeout = {3, 0};
        char watched[128];
        long long deadline;
        if (watch_armed(watched, sizeof(watched), &deadline)) {
            fd_set readable;
            long long left = deadline - (long long)time(NULL);
            struct timeval wait = {left > 0 ? (time_t)left : 0, 0};
            int ready = 0;
            FD_ZERO(&readable);
            FD_SET(server_fd, &readable);
            if (left > 0)
                ready = select(server_fd + 1, &readable, NULL, NULL, &wait);
            if (ready == 0) {
                roll_back(watched);
                continue;
            }
            if (ready < 0) continue;   /* EINTR: the deadline stands */
        }
        client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0) continue;
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &socket_timeout, sizeof(socket_timeout));
        setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &socket_timeout, sizeof(socket_timeout));
        detail[0] = '\0';
        if (!read_line(client_fd, line, sizeof(line))) {
            close(client_fd); continue;
        }
        /* READY <version>: a server that has started and listens says so
           while a watch is armed (#205). The watched version clears it. */
        if (strncmp(line, "READY ", 6) == 0) {
            char *version = line + 6;
            version[strcspn(version, " \n")] = '\0';
            if (watch_armed(watched, sizeof(watched), &deadline)) {
                char installed[128];
                /* The server says its own version (0.3.147); the package
                   is 0.3.147-1: the watch holds the package's. */
                if (strncmp(watched, version, strlen(version)) == 0 &&
                    (watched[strlen(version)] == '\0' ||
                     watched[strlen(version)] == '-') &&
                    installed_version("blit", installed, sizeof(installed)) &&
                    strcmp(installed, watched) == 0) {
                    char message[300];
                    disarm_watch();
                    remove_pair(UPDATE_PREVIOUS_DIR);
                    snprintf(message, sizeof(message), "%s is up; the watch is over",
                             watched);
                    helper_log(message);
                }
            } else {
                unlink(UPDATE_WATCH_MARKER);
            }
            write(client_fd, "OK\n", 3);
            close(client_fd);
            continue;
        }
        memset(packages, 0, sizeof(packages));
        count = parse_request(line, packages, signature);
        if (!installed_version("blit", before, sizeof(before)))
            before[0] = '\0';
        if (count > 0 && request_update(packages, count, signature, &blit,
                                        &compositor, detail, sizeof(detail))) {
            updated = 1;
            after_install(packages, blit, compositor, signature, before);
        }
        /* Installed or refused, a staged package has served its purpose;
           every deployment used to leave one behind (ADR 0232). So has
           the helper's copy. */
        for (int i = 0; i < count; ++i) {
            if (staged_path(packages[i].path))
                unlink(packages[i].path);
            if (packages[i].copy[0] != '\0')
                unlink(packages[i].copy);
        }
        if (!updated) {
            char response[COMMAND_DETAIL_CAPACITY + 8];
            if (detail[0] == '\0')
                snprintf(detail, sizeof(detail), "invalid update request");
            snprintf(response, sizeof(response), "ERROR %s\n", detail);
            write(client_fd, response, strlen(response));
        }
        if (updated)
            write(client_fd, "OK\n", 3);
        close(client_fd);
        if (updated) {
            /* The package may have changed the service unit itself. Reload
               the manager and perform a real unit restart so User=, groups,
               limits, and sandbox changes take effect; an in-process exec of
               blit-server cannot change those credentials. The helper then
               leaves, so the one just installed takes over (and with it
               any watch, from the private directory). */
            restart_blit();
            close(server_fd);
            unlink(UPDATE_SOCKET);
            return 0;
        }
    }
}
