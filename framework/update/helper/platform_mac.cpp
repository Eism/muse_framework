/*
 * SPDX-License-Identifier: GPL-3.0-only
 * MuseScore-CLA-applies
 *
 * MuseScore Studio
 * Music Composition & Notation
 *
 * Copyright (C) 2026 MuseScore Limited and others
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "platform.h"

#include <cctype>
#include <cerrno>
#include <csignal>
#include <ctime>

#include <CoreServices/CoreServices.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char** environ;

namespace {
void sleepMs(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, nullptr);
}

int runDetachedAndWait(const char* path, char* const argv[])
{
    pid_t pid = 0;
    int rc = posix_spawn(&pid, path, nullptr, nullptr, argv, environ);
    if (rc != 0) {
        return -1;
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
}

namespace platform {
bool waitForProcessExit(long long pid, int timeoutMs)
{
    const int step = 100;
    int waited = 0;
    while (waited < timeoutMs) {
        if (::kill(static_cast<pid_t>(pid), 0) != 0) {
            // EPERM means the process still exists
            return errno == ESRCH;
        }
        sleepMs(step);
        waited += step;
    }
    return ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
}

bool verifyInstall(const std::string& path, const std::string& team, const std::string& bundleId)
{
    //! NOTE: A plain codesign verify accepts any validly signed bundle,
    //! including ad-hoc signed ones anyone can produce. The requirement pins
    //! both the signer team and the bundle identifier to the host application,
    //! so neither a foreign bundle nor another product/major version signed by
    //! the same team passes.
    if (team.empty() || bundleId.empty()) {
        return false;
    }

    for (const char c : team) {
        if (!std::isalnum(static_cast<unsigned char>(c))) {
            return false;
        }
    }

    for (const char c : bundleId) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isalnum(uc) && c != '.' && c != '-' && c != '_') {
            return false;
        }
    }

    const std::string requirement = "=anchor apple generic and identifier \"" + bundleId
                                    + "\" and certificate leaf[subject.OU] = \"" + team + "\"";

    char* const argv[] = {
        const_cast<char*>("codesign"),
        const_cast<char*>("--verify"),
        const_cast<char*>("--deep"),
        const_cast<char*>("--strict"),
        const_cast<char*>("-R"),
        const_cast<char*>(requirement.c_str()),
        const_cast<char*>(path.c_str()),
        nullptr
    };
    return runDetachedAndWait("/usr/bin/codesign", argv) == 0;
}

void postSwap(const std::string& path, const std::string& /*postSwapArg*/)
{
    //! NOTE: RENAME_SWAP preserves timestamps and does not notify
    //! LaunchServices, so Finder, Spotlight and the Dock may keep serving a
    //! stale icon or stale bundle metadata from cache until the bundle's mtime
    //! advances and LaunchServices re-indexes it.
    ::utimensat(AT_FDCWD, path.c_str(), nullptr, 0);

    CFURLRef url = ::CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(path.c_str()),
        static_cast<CFIndex>(path.size()),
        /*isDirectory*/ true);
    if (url) {
        ::LSRegisterURL(url, /*inUpdate*/ true);
        ::CFRelease(url);
    }
}

bool relaunch(const std::string& path)
{
    char* const argv[] = {
        const_cast<char*>("open"),
        const_cast<char*>(path.c_str()),
        nullptr
    };
    return runDetachedAndWait("/usr/bin/open", argv) == 0;
}
}
