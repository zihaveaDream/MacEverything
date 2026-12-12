#pragma once
#include <spawn.h>
#include <sys/wait.h>
#include <cerrno>
#include <string>

extern char** environ;

// The production watcher ignores its own process. Pass the directory as a
// positional parameter so paths with whitespace stay literal.
inline bool runEventWriter(const std::string& directory, std::string script) {
    std::string shell = "/bin/sh", option = "-ec", name = "event-writer", root = directory;
    char* args[] = {shell.data(), option.data(), script.data(), name.data(), root.data(), nullptr};
    pid_t child;
    if (posix_spawn(&child, shell.c_str(), nullptr, nullptr, args, environ)) return false;
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
