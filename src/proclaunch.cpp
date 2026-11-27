#include "proclaunch.h"
#include <string>
#include <vector>

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace {

std::string escape_arg(const std::string& arg) {
    bool need_quotes = arg.empty() || 
        arg.find_first_of(" \t\n\v\"") != std::string::npos;

    if (!need_quotes) {
        return arg;
    }

    std::string out;
    out.push_back('"');

    for (size_t i = 0; i < arg.size(); ++i) {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++backslashes;
            ++i;
        }

        if (i == arg.size()) {
            /* Слеши перед закрывающей кавычкой удваиваются */
            out.append(backslashes * 2, '\\');
            break;
        } else if (arg[i] == '"') {
            /* Слеши перед кавычкой удваиваются + экранируем кавычку */
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(arg[i]);
        }
    }

    out.push_back('"');
    return out;
}

std::string build_command_line(const char *const argv[]) {
    std::string cmd;
    for (size_t i = 0; argv[i] != nullptr; ++i) {
        if (i > 0) {
            cmd.push_back(' ');
        }
        cmd += escape_arg(argv[i]);
    }
    return cmd;
}

} // namespace

extern "C" int pl_start(const char *const argv[], pl_process *proc) {
    if (!argv || !argv[0] || !proc) return -1;

    std::string cmd_str = build_command_line(argv);
    /* CreateProcessA требует изменяемый буфер */
    std::vector<char> cmd_buf(cmd_str.begin(), cmd_str.end());
    cmd_buf.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    BOOL ok = CreateProcessA(
        nullptr,
        cmd_buf.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        nullptr,
        &si,
        &pi
    );

    if (!ok) {
        return -1;
    }

    CloseHandle(pi.hThread);
    proc->handle = reinterpret_cast<intptr_t>(pi.hProcess);
    proc->pid = static_cast<long>(pi.dwProcessId);
    return 0;
}

extern "C" int pl_wait(pl_process *proc, int *exit_code) {
    if (!proc || proc->handle == 0 || proc->handle == -1) return -1;

    HANDLE h = reinterpret_cast<HANDLE>(proc->handle);
    if (WaitForSingleObject(h, INFINITE) == WAIT_FAILED) {
        return -1;
    }

    DWORD code = 0;
    if (!GetExitCodeProcess(h, &code)) {
        CloseHandle(h);
        proc->handle = -1;
        return -1;
    }

    CloseHandle(h);
    proc->handle = -1;

    if (exit_code) {
        *exit_code = static_cast<int>(code);
    }
    return 0;
}

extern "C" int pl_poll(pl_process *proc, int *exit_code) {
    if (!proc || proc->handle == 0 || proc->handle == -1) return -1;

    HANDLE h = reinterpret_cast<HANDLE>(proc->handle);
    DWORD res = WaitForSingleObject(h, 0);

    if (res == WAIT_TIMEOUT) {
        return 0;
    }
    if (res == WAIT_FAILED) {
        return -1;
    }

    DWORD code = 0;
    if (!GetExitCodeProcess(h, &code)) {
        CloseHandle(h);
        proc->handle = -1;
        return -1;
    }

    CloseHandle(h);
    proc->handle = -1;

    if (exit_code) {
        *exit_code = static_cast<int>(code);
    }
    return 1;
}

#else /* POSIX (Linux / macOS) */

#include <cerrno>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

int parse_status(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

} // namespace

extern "C" int pl_start(const char *const argv[], pl_process *proc) {
    if (!argv || !argv[0] || !proc) return -1;

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -1;
    }

    if (fcntl(pipefd[0], F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(pipefd[1], F_SETFD, FD_CLOEXEC) == -1) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }

    if (pid == 0) {
        close(pipefd[0]);

        execvp(argv[0], const_cast<char *const *>(argv));

        int err = errno;
        ssize_t ignored = write(pipefd[1], &err, sizeof(err));
        static_cast<void>(ignored);
        close(pipefd[1]);
        _exit(127);
    }

    close(pipefd[1]);

    int child_err = 0;
    ssize_t n;
    while ((n = read(pipefd[0], &child_err, sizeof(child_err))) == -1 && errno == EINTR) {
    }
    close(pipefd[0]);

    if (n > 0) {
        int status;
        while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
        errno = child_err;
        return -1;
    }

    proc->handle = -1;
    proc->pid = static_cast<long>(pid);
    return 0;
}

extern "C" int pl_wait(pl_process *proc, int *exit_code) {
    if (!proc || proc->pid <= 0) return -1;

    int status = 0;
    pid_t res;
    do {
        res = waitpid(static_cast<pid_t>(proc->pid), &status, 0);
    } while (res == -1 && errno == EINTR);

    if (res <= 0) {
        return -1;
    }

    proc->pid = -1;
    if (exit_code) {
        *exit_code = parse_status(status);
    }
    return 0;
}

extern "C" int pl_poll(pl_process *proc, int *exit_code) {
    if (!proc || proc->pid <= 0) return -1;

    int status = 0;
    pid_t res;
    do {
        res = waitpid(static_cast<pid_t>(proc->pid), &status, WNOHANG);
    } while (res == -1 && errno == EINTR);

    if (res == 0) {
        return 0;
    }
    if (res < 0) {
        return -1;
    }

    proc->pid = -1;
    if (exit_code) {
        *exit_code = parse_status(status);
    }
    return 1;
}

#endif /* _WIN32 */
