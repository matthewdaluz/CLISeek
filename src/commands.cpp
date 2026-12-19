#include "cliseek.hpp"

#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace cli {
namespace {
using namespace std::chrono;
struct Capture {
    int fd = -1;
    string data;
    bool truncated = false;
    ~Capture() { stop(); }
    void stop() {
        if (fd >= 0) close(fd);
        fd = -1;
    }
    void readSome() {
        char buffer[8192];
        ssize_t n = read(fd, buffer, sizeof buffer);
        if (n <= 0) {
            if (n == 0 || (errno != EINTR && errno != EAGAIN)) stop();
            return;
        }
        const size_t keep = std::min<size_t>(n, 65536 - data.size());
        data.append(buffer, keep);
        if (keep < static_cast<size_t>(n)) truncated = true;
    }
    string text(const string& key) const {
        auto clean =
            Json::parse(Json(data).dump(-1, ' ', false, Json::error_handler_t::replace)).get<string>();
        return safe(redact(clean, key)) + (truncated ? "\n[truncated]" : "");
    }
};

string execute(const string& cmd, bool root, const Runner& runner, const string& key) {
    if (access("/usr/bin/timeout", X_OK) || access("/bin/bash", X_OK))
        return "Command unavailable. Install Bash and GNU coreutils.";
    if (root && (access(runner.sudoPath.c_str(), X_OK) || !isatty(STDIN_FILENO)))
        return "Sudo requires an installed sudo executable and an interactive terminal.";

    // A fixed argv keeps the script a single Bash argument. For sudo, timeout must
    // run inside the privileged process so it can signal the whole command group.
    string duration = std::to_string(runner.timeout) + "s";
    std::vector<const char*> args;
    if (root) args = {runner.sudoPath.c_str(), "-k", "--"};
    args.insert(args.end(), {"/usr/bin/timeout", "--kill-after=3s", duration.c_str(), "/bin/bash",
                             "--noprofile", "--norc", "-c", cmd.c_str(), nullptr});
    int out[2], err[2];
    if (pipe2(out, O_CLOEXEC)) return "Cannot create output pipe.";
    if (pipe2(err, O_CLOEXEC)) {
        close(out[0]);
        close(out[1]);
        return "Cannot create error pipe.";
    }
    auto pid = fork();
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        int nullFd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (dup2(nullFd, STDIN_FILENO) < 0 || dup2(out[1], STDOUT_FILENO) < 0 ||
            dup2(err[1], STDERR_FILENO) < 0)
            _exit(126);
        if (!root && (setsid() < 0 || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))) _exit(126);
        unsetenv("BASH_ENV");
        unsetenv("ENV");
        unsetenv("DEEPSEEK_API_KEY");
        execv(args.front(), const_cast<char* const*>(args.data()));
        _exit(127);
    }
    close(out[1]);
    close(err[1]);
    Capture stdoutPipe{out[0], {}}, stderrPipe{err[0], {}};
    if (pid < 0) return "Could not start command.";
    int status = 0;
    bool finished = false, stopping = false;
    auto stopTime = steady_clock::now();
    auto finishedAt = stopTime;
    while (!finished || stdoutPipe.fd >= 0 || stderrPipe.fd >= 0) {
        if (!finished) {
            auto result = waitpid(pid, &status, WNOHANG);
            if (result == pid || (result < 0 && errno != EINTR)) {
                finished = true;
                finishedAt = steady_clock::now();
            }
        }
        if (interrupted && !finished) {
            if (!stopping) {
                stopping = true;
                stopTime = steady_clock::now();
                kill(root ? pid : -pid, SIGTERM);
            } else if (steady_clock::now() - stopTime > seconds(3)) {
                kill(root ? pid : -pid, SIGKILL);
            }
        }
        // Descendants can hold a pipe open after their launching shell exits.
        if (finished && steady_clock::now() - finishedAt > milliseconds(300)) break;
        if (finished && stdoutPipe.fd < 0 && stderrPipe.fd < 0) break;
        pollfd fds[] = {{stdoutPipe.fd, POLLIN, 0}, {stderrPipe.fd, POLLIN, 0}};
        if (poll(fds, 2, 50) > 0) {
            if (fds[0].revents) stdoutPipe.readSome();
            if (fds[1].revents) stderrPipe.readSome();
        }
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    string result = "Exit " + std::to_string(code);
    if (code == 124) result += " (timeout or command returned 124)";
    if (interrupted) result += " (cancelled)";
    return result + "\nstdout\n" + stdoutPipe.text(key) + "\nstderr\n" + stderrPipe.text(key);
}
} // namespace

string Runner::run(const Json& call, Mode mode, const string& key) const {
    if (mode == Mode::Off || interrupted) return "Command disabled or cancelled.";
    auto args = Json::parse(call.at("function").at("arguments").get<string>());
    string cmd = args.at("command");
    bool root = args.at("root");
    if (cmd.find(key) != string::npos) return "Command refused because it contains the API key.";
    std::cout << (root ? "\n[ROOT] " : "\n[USER] ") << safe(fs::current_path().string()) << "\n"
              << cmd << "\n--- End of command ---\n"
              << std::flush;
    if (root && !allowRoot) {
        std::cout << "Sudo is disabled.\n";
        return "Sudo disabled. Do not attempt to elevate privileges.";
    }
    if (mode == Mode::Manual && !confirm("Run this command?")) return "Command declined by user.";
    if (interrupted) return "Cancelled.";
    string result = execute(cmd, root, *this, key);
    std::cout << result << "\n--- End of result ---\n" << std::flush;
    if (interrupted || (mode == Mode::Manual && !confirm("Save and share this result with DeepSeek?")))
        return "Command ran. Result withheld by user.";
    return result;
}
} // namespace cli
