// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <csignal>
#include <utility>
#include <sys/wait.h>
#include <unistd.h>

namespace test
{
/// @brief  Tells whether the callable aborts (fails an assertion), in a child process.
template <typename F>
bool aborts(F&& f)
{
    const pid_t pid = fork();
    if (pid == 0)
    {
        // the child's assertion message isn't part of the test output
        close(STDERR_FILENO);
        std::forward<F>(f)();
        _exit(0);
    }
    int status{};
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) and (WTERMSIG(status) == SIGABRT);
}
} // namespace test
