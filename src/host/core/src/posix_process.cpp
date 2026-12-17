#include "netherlink/host/posix_process.hpp"

#include "netherlink/host/adb.hpp"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#endif

namespace nl::host {
namespace {

using Clock = std::chrono::steady_clock;

// A negative output fd denotes a detached daemon. Never inherit a terminal or an AI agent's stdio pipes.
Result<pid_t> spawn(const std::filesystem::path& executable, const std::vector<std::string>& args, int output) {
    const bool detached = output < 0;
    const auto failed = [&](int error) {
        return makeError(detached ? ErrorCode::daemon_unavailable : ErrorCode::transport_not_available,
                         "Cannot start " + executable.string() + ": " + std::strerror(error));
    };
    std::vector<char*> argv{const_cast<char*>(executable.c_str())};
    for (const auto& arg : args) {
        if (arg.find('\0') != std::string::npos) return failed(EINVAL);
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    posix_spawnattr_t attr;
    posix_spawn_file_actions_t actions;
    int rc = posix_spawnattr_init(&attr);
    if (rc) return failed(rc);
    rc = posix_spawn_file_actions_init(&actions);
    if (rc) {
        posix_spawnattr_destroy(&attr);
        return failed(rc);
    }
    short flags = 0;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT; // macOS: notably, don't leak daemon listeners into adb server
#endif
#ifdef POSIX_SPAWN_SETSID
    if (detached) flags |= POSIX_SPAWN_SETSID;
#else
    if (detached) flags |= POSIX_SPAWN_SETPGROUP;
#endif
    rc = posix_spawnattr_setflags(&attr, flags);
    if (!rc) rc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!rc) {
        rc = detached ? posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0)
                      : posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO);
    }
    if (!rc) rc = posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
    if (!rc) rc = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
#endif
#endif
#ifdef __APPLE__
    char** env = *_NSGetEnviron();
#else
    char** env = environ;
#endif
    pid_t child = -1;
    if (!rc) rc = posix_spawn(&child, executable.c_str(), &actions, &attr, argv.data(), env);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc) return failed(rc);
    return child;
}

struct Pipe {
    int ends[2]{-1, -1};
    ~Pipe() {
        for (int fd : ends) {
            if (fd >= 0) close(fd);
        }
    }

    bool open() {
        if (pipe(ends) != 0) return false;
        for (int& fd : ends) {
            if (fd <= STDERR_FILENO) {
                const int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
                if (copy < 0) return false;
                close(fd);
                fd = copy;
            }
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return false;
        }
        return fcntl(ends[0], F_SETFL, O_NONBLOCK) == 0;
    }
};

} // namespace

Result<void> spawnDaemonProcess(const std::filesystem::path& executable) {
    auto child = spawn(executable, {"daemon", "run"}, -1);
    if (!child) return child.error();
    return {};
}

Result<adb::RunResult> adb::run(const std::filesystem::path& executable, const std::vector<std::string>& args,
                                const std::chrono::milliseconds timeout) {
    Pipe output;
    if (!output.open()) return makeError(ErrorCode::internal_error, "Cannot create a pipe for adb");
    const auto deadline = Clock::now() + timeout;
    auto child = spawn(executable, args, output.ends[1]);
    if (!child) return child.error();
    close(output.ends[1]);
    output.ends[1] = -1;

    RunResult result;
    pollfd reader{output.ends[0], POLLIN, 0};
    // Drain in bounded batches: an endlessly writing child must not bypass the deadline.
    const auto drain = [&] {
        for (int i = 0; i < 64 && reader.fd >= 0; ++i) {
            char buf[4096];
            const auto n = read(reader.fd, buf, sizeof buf);
            if (n == 0) reader.fd = -1;
            if (n <= 0) break;
            result.output.append(buf, static_cast<std::size_t>(n));
        }
    };
    int status = 0;
    for (;;) {
        drain();
        const auto pid = waitpid(child.value(), &status, WNOHANG);
        if (pid == child.value()) {
            // adb server may keep the write end open after the client exits. Do not wait for EOF.
            drain();
            result.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            return result;
        }
        if (pid < 0 && errno != EINTR) return makeError(ErrorCode::internal_error, "Cannot wait for adb");
        if (Clock::now() >= deadline) {
            kill(child.value(), SIGKILL);
            while (waitpid(child.value(), &status, 0) < 0 && errno == EINTR) {}
            return makeError(ErrorCode::timeout, "adb did not finish in time: adb " + (args.empty() ? std::string() : args.front()));
        }
        poll(&reader, 1, 20);
    }
}

} // namespace nl::host
