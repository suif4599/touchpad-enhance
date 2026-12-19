#include "control/capabilities.h"
#include "control/emulator.h"
#include "control/ipc.h"
#include "control/state.h"
#include "control/touchpad.h"

#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <cerrno>
#include <cstring>
#include <thread>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void drainInotify(int fd) {
    char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) {}
}

} // namespace

int main(int argc, char** argv) {
#ifdef TOUCHPAD_DEVICE
    std::string deviceFile = TOUCHPAD_DEVICE;
#else
    std::string deviceFile;
#endif

    State initial = State::Active;
    if (argc >= 2) {
        auto parsed = stateFromString(argv[1]);
        if (!parsed) {
            std::cerr << "Invalid initial state: " << argv[1] << "\n";
            std::cerr << "Valid: active | inactive | disable-touchpad\n";
            return 2;
        }
        initial = *parsed;
    }

    AtomicState state{initial};

    int inotifyFd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (inotifyFd < 0) {
        std::cerr << "inotify_init1 failed: " << std::strerror(errno) << "\n";
        return 1;
    }
    if (inotify_add_watch(inotifyFd, "/dev/input",
            IN_CREATE | IN_DELETE | IN_ATTRIB | IN_MOVED_TO | IN_MOVED_FROM) < 0) {
        std::cerr << "inotify_add_watch /dev/input failed: "
                  << std::strerror(errno) << "\n";
        close(inotifyFd);
        return 1;
    }

    // Self-pipe so the IPC thread can be woken for shutdown.
    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) < 0) {
        std::cerr << "warning: pipe() failed; IPC thread will not be joinable\n";
        pipefd[0] = pipefd[1] = -1;
    }

    std::thread ipcThread([&state, shutdownFd = pipefd[0]]() {
        if (shutdownFd < 0) return;
        try {
            ipc::serve(state, shutdownFd);
        } catch (const std::exception& e) {
            std::cerr << "ipc server error: " << e.what() << "\n";
        }
    });

    std::unique_ptr<Emulator> emulator;
    std::unique_ptr<Touchpad> tp;
    std::string activePath;

    auto releaseDevice = [&]() {
        tp.reset();
        emulator.reset();
        activePath.clear();
    };

    auto acquireDevice = [&]() {
        std::string path;
        if (!deviceFile.empty()) {
            if (access(deviceFile.c_str(), F_OK) != 0) return;
            path = deviceFile;
        } else {
            std::vector<std::string> found;
            try {
                found = touchpad::findTouchpads();
            } catch (const std::exception& e) {
                std::cerr << e.what() << "\n";
                return;
            }
            if (found.empty()) return;
            if (found.size() > 1) {
                std::cerr << "Multiple touchpad devices found; waiting for a single touchpad\n";
                return;
            }
            path = found[0];
        }

        int fd;
        try {
            fd = touchpad::openAndGrab(path);
        } catch (const std::exception& e) {
            std::cerr << e.what() << " (" << path << ")\n";
            return;
        }

        std::unique_ptr<Emulator> emu;
        try {
            Capabilities caps = queryCapabilities(fd);
            emu = std::make_unique<Emulator>(touchpad::VENDOR_ID,
                                             touchpad::PRODUCT_ID,
                                             "Touchpad Enhancer", caps);
            tp = std::make_unique<Touchpad>(fd, *emu, state,
                                            INVERTY == 1, INVERTX == 1);
            emulator = std::move(emu);
            activePath = path;
        } catch (const std::exception& e) {
            std::cerr << e.what() << "\n";
            if (!emu) {
                ioctl(fd, EVIOCGRAB, 0);
                close(fd);
            }
            tp.reset();
            emulator.reset();
        }
    };

    auto stillValid = [&]() {
        if (!deviceFile.empty()) {
            return access(deviceFile.c_str(), F_OK) == 0;
        }
        try {
            auto found = touchpad::findTouchpads();
            return found.size() == 1 && found[0] == activePath;
        } catch (const std::exception&) {
            return false;
        }
    };

    while (true) {
        if (!tp) acquireDevice();

        struct pollfd fds[3];
        nfds_t nfds = 0;
        int tpIdx = -1;
        if (tp) {
            tpIdx = static_cast<int>(nfds);
            fds[nfds++] = {tp->deviceFd(), POLLIN, 0};
        }
        int inotifyIdx = static_cast<int>(nfds);
        fds[nfds++] = {inotifyFd, POLLIN, 0};
        int pipeIdx = -1;
        if (pipefd[0] >= 0) {
            pipeIdx = static_cast<int>(nfds);
            fds[nfds++] = {pipefd[0], POLLIN, 0};
        }

        int r = poll(fds, nfds, -1);
        if (r < 0) {
            if (errno == EINTR) continue;
            std::cerr << "poll failed: " << std::strerror(errno) << "\n";
            break;
        }
        if (pipeIdx >= 0 && (fds[pipeIdx].revents & POLLIN)) break;

        bool deviceEvent = false;
        if (fds[inotifyIdx].revents & POLLIN) {
            drainInotify(inotifyFd);
            deviceEvent = true;
        }

        if (tp && tpIdx >= 0 &&
            (fds[tpIdx].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            releaseDevice();
            continue;
        }

        if (tp && deviceEvent && !stillValid()) {
            releaseDevice();
            continue;
        }

        if (tp && tpIdx >= 0 && (fds[tpIdx].revents & POLLIN)) {
            try {
                tp->next();
            } catch (const touchpad::DeviceRemoved&) {
                releaseDevice();
            } catch (const std::exception& e) {
                std::cerr << "touchpad error: " << e.what() << "\n";
                break;
            }
        }
    }

    releaseDevice();
    close(inotifyFd);

    if (pipefd[1] >= 0) {
        char c = 0;
        ssize_t n;
        do { n = write(pipefd[1], &c, 1); } while (n < 0 && errno == EINTR);
        (void)n;
    }
    if (ipcThread.joinable()) ipcThread.join();

    return 1;
}
