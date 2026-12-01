#include "launch.h"

#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

namespace atrium {

namespace {

// Splits an Exec value into arguments per the Desktop Entry spec: double quotes
// group, a backslash escapes a following character inside and outside quotes,
// and the string is otherwise split on spaces.
//
// Field codes (%f, %F, %u, %U, %i, %c, %k, %d, %D, %n, %N, %v, %m) are removed:
// this dock has no file or URL to pass, and leaving them in would hand the
// program a literal "%U" as an argument.
std::vector<std::string> SplitExec(const std::string& exec)
{
    std::vector<std::string> args;
    std::string cur;
    bool inQuotes = false;
    bool haveWord = false;

    for (size_t i = 0; i < exec.size(); ++i)
    {
        const char c = exec[i];
        if (inQuotes)
        {
            if (c == '\\' && i + 1 < exec.size())
            {
                const char n = exec[++i];
                // Inside quotes only these escapes are defined.
                if (n == '"' || n == '`' || n == '$' || n == '\\')
                    cur += n;
                else
                {
                    cur += '\\';
                    cur += n;
                }
            }
            else if (c == '"')
            {
                inQuotes = false;
            }
            else
            {
                cur += c;
            }
            haveWord = true;
            continue;
        }

        if (c == '\\' && i + 1 < exec.size())
        {
            cur += exec[++i];
            haveWord = true;
            continue;
        }
        if (c == '"')
        {
            inQuotes = true;
            haveWord = true;
            continue;
        }
        if (c == ' ' || c == '\t')
        {
            if (haveWord)
            {
                args.push_back(cur);
                cur.clear();
                haveWord = false;
            }
            continue;
        }
        if (c == '%' && i + 1 < exec.size())
        {
            // Field code: drop it. "%%" is a literal percent.
            const char code = exec[i + 1];
            ++i;
            if (code == '%')
                cur += '%';
            haveWord = true;
            continue;
        }
        cur += c;
        haveWord = true;
    }
    if (haveWord)
        args.push_back(cur);
    return args;
}

} // namespace

bool LaunchExec(const std::string& exec, const std::string& workdir, std::string* error)
{
    std::vector<std::string> args = SplitExec(exec);
    if (args.empty() || args[0].empty())
    {
        *error = "empty Exec line";
        return false;
    }

    // Build argv before forking: allocating in the child after fork is not
    // async-signal-safe and the child may be multi-threaded.
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    const char* workdirC = workdir.empty() ? nullptr : workdir.c_str();

    const pid_t pid = fork();
    if (pid < 0)
    {
        *error = std::string("fork: ") + strerror(errno);
        return false;
    }
    if (pid == 0)
    {
        // Child: detach from the dock's session so closing it does not kill
        // the app, and let its output go to the journal rather than our tty.
        setsid();
        if (workdirC)
        {
            if (chdir(workdirC) != 0)
            {
                // A missing WorkingDirectory is not fatal; the app still runs.
            }
        }
        const int devNull = open("/dev/null", O_RDWR);
        if (devNull >= 0)
        {
            // The launched app must not write into the dock's stdout/stderr:
            // that output belongs to the dock's own log, and a chatty program
            // would drown it.
            dup2(devNull, STDIN_FILENO);
            dup2(devNull, STDOUT_FILENO);
            dup2(devNull, STDERR_FILENO);
            if (devNull > STDERR_FILENO)
                close(devNull);
        }
        execvp(argv[0], argv.data());
        _exit(127); // exec failed; the parent will notice via the exit status
    }

    // Reap the child shortly after so it does not linger as a zombie. A
    // launched GUI app keeps running with its own parent (init/reaper) once we
    // exit, so a blocking wait on a long-lived app is not acceptable here.
    int status = 0;
    const pid_t reaped = waitpid(pid, &status, WNOHANG);
    if (reaped == pid && WIFEXITED(status) && WEXITSTATUS(status) == 127)
    {
        *error = "cannot execute " + args[0];
        return false;
    }
    return true;
}

} // namespace atrium
