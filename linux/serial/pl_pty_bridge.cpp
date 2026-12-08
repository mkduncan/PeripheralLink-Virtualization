/*
 * PeripheralLink-Virtualization — Linux OS-Visible Virtual Serial Port (V3 via PTY).
 *
 * Allocates a real kernel pseudo-terminal pair (/dev/ptmx -> /dev/pts/N) and serves
 * the PL-REF-LP1 PLDL command engine over the master side so unmodified third-party
 * Linux applications (stty, screen, pyserial/termios, PeripheralLink serial:) talk
 * through the genuine Linux TTY kernel subsystem.
 *
 * Documented PTY parity limitation (Section 7.1): Linux PTYs reproduce raw byte
 * streams, termios framing state storage, flush/drain, and EOF/hangup, but do NOT
 * emulate hardware RS-232 modem control voltages (CTS/DSR/DCD/RI) or UART framing/
 * parity bit errors on the wire. Use QEMU UART (V4) or V1 simulation for those.
 */

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <string>
#include <termios.h>
#include <unistd.h>
#include <vector>

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

int main(int argc, char** argv) {
    int max_ms = (argc >= 2) ? std::atoi(argv[1]) : 5000;
    if (max_ms <= 0 || max_ms > 120000) max_ms = 5000;

    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);

    int master_fd = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (master_fd < 0) {
        std::perror("posix_openpt");
        return 1;
    }
    if (grantpt(master_fd) != 0 || unlockpt(master_fd) != 0) {
        std::perror("grantpt/unlockpt");
        close(master_fd);
        return 1;
    }
    char* slave_name = ptsname(master_fd);
    if (!slave_name) {
        std::perror("ptsname");
        close(master_fd);
        return 1;
    }

    struct termios tio{};
    if (tcgetattr(master_fd, &tio) == 0) {
        cfmakeraw(&tio);
        tcsetattr(master_fd, TCSANOW, &tio);
    }

    /* Emit slave device path immediately so callers / independent oracles can open it */
    std::cout << "PTY_SLAVE=" << slave_name << std::endl;

    std::string darkness = "12";
    uint64_t jobs = 0;
    std::string rx_line;
    int elapsed_ms = 0;

    while (!g_stop.load() && elapsed_ms < max_ms) {
        struct pollfd pfd{master_fd, POLLIN, 0};
        int rc = poll(&pfd, 1, 25);
        if (rc == 0) { elapsed_ms += 25; continue; }
        if (rc < 0) break;
        if (pfd.revents & POLLIN) {
            char buf[512];
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n <= 0) { elapsed_ms += 25; continue; }
            for (ssize_t i = 0; i < n; ++i) {
                char c = buf[i];
                if (c == '\r' || c == '\n') {
                    if (rx_line.empty()) continue;
                    std::string cmd = rx_line;
                    rx_line.clear();
                    std::string rep;
                    if (cmd == "@ID?") {
                        rep = "PL-REF-LP1 FW=1.0.0 SN=PLREF-000001 PROTO=PLDL-1\r\n";
                    } else if (cmd == "@STAT?") {
                        rep = "STATE=READY PAPER=OK COVER=CLOSED JOBS=" + std::to_string(jobs) + " IFACE=pty\r\n";
                    } else if (cmd == "@GET media.darkness") {
                        rep = "media.darkness=" + darkness + "\r\n";
                    } else if (cmd.rfind("@SET media.darkness=", 0) == 0) {
                        darkness = cmd.substr(20);
                        rep = "OK media.darkness=" + darkness + "\r\n";
                    } else if (cmd.rfind("@PRINT", 0) == 0) {
                        jobs++;
                        rep = "OK PRINTED 1\r\n";
                    } else {
                        rep = "ERR UNKNOWN_CMD\r\n";
                    }
                    ssize_t w = write(master_fd, rep.data(), rep.size());
                    (void)w;
                } else if (rx_line.size() < 4096) {
                    rx_line.push_back(c);
                }
            }
        }
    }

    close(master_fd);
    return 0;
}
