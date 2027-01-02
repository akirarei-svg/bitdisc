#include "bd_wifi.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "util.h"

#define PROFILE_DIR "/tmp/sdcard/bitdisc_profile"
#define WIFI_TIMEOUT_MS 90000U
#define WIFI_STOP_MS 250U

static char script_path[640];
static void (*on_change)(void);

static pid_t child_pid;
static int channel = -1;
static bool busy;
static bool stopping;
static bool timed_out;
static bool want_scan_on_ready;
static bool need_scan_after_done;
static uint64_t op_started_ms;

static bool ui_dirty;

static char connected_bssid[18];
static char status_msg[128] = "Off";
static bd_wifi_entry entries[BD_WIFI_MAX_ROWS];
static int entry_count;

static char rx_line[768];
static size_t rx_len;
static bool rx_overflow;
static char tx_buf[512];
static size_t tx_len;

static void notify(void)
{
    ui_dirty = true;
    if (on_change)
        on_change();
}

bool bd_wifi_take_dirty(void)
{
    bool v = ui_dirty;
    ui_dirty = false;
    return v;
}

static void flush_tx(void)
{
    while (channel >= 0 && tx_len > 0) {
        ssize_t n = send(channel, tx_buf, tx_len, MSG_NOSIGNAL);
        if (n > 0) {
            if ((size_t)n < tx_len)
                memmove(tx_buf, tx_buf + n, tx_len - (size_t)n);
            tx_len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void set_busy(bool active)
{
    busy = active;
    op_started_ms = now_ms();
}

static void stop_radio(const char *msg)
{
    if (!child_pid || stopping)
        return;
    kill(-child_pid, SIGTERM);
    stopping = true;
    tx_len = 0;
    set_busy(true);
    snprintf(status_msg, sizeof(status_msg), "%s", msg);
    notify();
}

static bool send_cmd(const char *cmd, const bd_wifi_entry *e, const char *password)
{
    if (channel < 0 || !child_pid || stopping)
        return false;
    if (strcmp(cmd, "scan") != 0 && strcmp(cmd, "forget") != 0 && strcmp(cmd, "auto") != 0)
        connected_bssid[0] = '\0';

    char req[192];
    int len = snprintf(req, sizeof(req), "%s\t%s\t%s\t%s\n", cmd,
                       e ? e->address : "", e ? e->ssid_hex : "",
                       password ? password : "");
    if (len < 0 || (size_t)len >= sizeof(req)) {
        memset(req, 0, sizeof(req));
        snprintf(status_msg, sizeof(status_msg), "Permintaan terlalu panjang");
        notify();
        return false;
    }

    flush_tx();
    bool ok = false;
    if (tx_len == 0) {
        size_t off = 0;
        ok = true;
        while (off < (size_t)len) {
            ssize_t sent = send(channel, req + off, (size_t)len - off, MSG_NOSIGNAL);
            if (sent > 0) {
                off += (size_t)sent;
            } else if (sent < 0 && errno == EINTR) {
                continue;
            } else if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                size_t rem = (size_t)len - off;
                if (rem <= sizeof(tx_buf)) {
                    memcpy(tx_buf, req + off, rem);
                    tx_len = rem;
                } else {
                    ok = false;
                }
                break;
            } else {
                ok = false;
                break;
            }
        }
    } else if (tx_len + (size_t)len <= sizeof(tx_buf)) {
        memcpy(tx_buf + tx_len, req, (size_t)len);
        tx_len += (size_t)len;
        flush_tx();
        ok = true;
    }
    memset(req, 0, sizeof(req));
    if (!ok) {
        stop_radio("Layanan Wi-Fi error");
        return false;
    }
    set_busy(true);
    notify();
    return true;
}

static bool valid_bssid(const char *addr)
{
    if (strlen(addr) != 17)
        return false;
    for (size_t i = 0; i < 17; ++i)
        if ((i % 3) == 2 ? addr[i] != ':' : !isxdigit((unsigned char)addr[i]))
            return false;
    return true;
}

static unsigned char decode_ssid_byte(const char **p)
{
    const char *cur = *p;
    unsigned char v = (unsigned char)*cur++;
    if (v == '\\' && *cur) {
        v = (unsigned char)*cur++;
        if (v == 'x' && isxdigit((unsigned char)cur[0]) && isxdigit((unsigned char)cur[1])) {
            char hex[3] = {cur[0], cur[1], '\0'};
            v = (unsigned char)strtoul(hex, NULL, 16);
            cur += 2;
        } else if (v == 'n') {
            v = '\n';
        } else if (v == 'r') {
            v = '\r';
        } else if (v == 't') {
            v = '\t';
        } else if (v == 'e') {
            v = 0x1b;
        }
    }
    *p = cur;
    return v;
}

static void add_row(char *record)
{
    char *flags = strchr(record, '\t');
    if (!flags || entry_count >= BD_WIFI_MAX_ROWS)
        return;
    *flags++ = '\0';
    char *name = strchr(flags, '\t');
    if (!name || !valid_bssid(record) || !name[1])
        return;
    *name++ = '\0';

    for (int i = 0; i < entry_count; ++i)
        if (strcmp(entries[i].address, record) == 0)
            return;

    bd_wifi_entry *e = &entries[entry_count++];
    snprintf(e->address, sizeof(e->address), "%s", record);
    e->ssid_hex[0] = '\0';
    size_t len = 0;
    const char *enc = name;
    while (*enc && len < 32) {
        unsigned char b = decode_ssid_byte(&enc);
        snprintf(e->ssid_hex + len * 2, 3, "%02x", (unsigned int)b);
        e->name[len++] = (b < 32 || b == 127) ? '?' : (char)b;
    }
    e->name[len] = '\0';

    if (strstr(flags, "PSK"))
        e->security = "WPA/WPA2";
    else if (strstr(flags, "[ESS]") && !strstr(flags, "WPA") && !strstr(flags, "RSN") && !strstr(flags, "WEP"))
        e->security = "Open";
    else
        e->security = "Unsupported";
}

static void handle_line(void)
{
    char *payload = strchr(rx_line, '\t');
    if (!payload || stopping)
        return;
    *payload++ = '\0';

    if (strcmp(rx_line, "READY") == 0) {
        if (want_scan_on_ready) {
            want_scan_on_ready = false;
            bd_wifi_scan();
        } else {
            send_cmd("auto", NULL, NULL);
        }
    } else if (strcmp(rx_line, "ROW") == 0) {
        add_row(payload);
        notify();
    } else if (strcmp(rx_line, "LINK") == 0) {
        snprintf(connected_bssid, sizeof(connected_bssid), "%s", payload);
        notify();
    } else if (strcmp(rx_line, "STATUS") == 0) {
        if (!entry_count && strcmp(payload, "Select a network") == 0)
            snprintf(status_msg, sizeof(status_msg), "No Wi-Fi found");
        else
            snprintf(status_msg, sizeof(status_msg), "%s", payload);
        notify();
    } else if (strcmp(rx_line, "DONE") == 0) {
        set_busy(false);
        if (need_scan_after_done && child_pid && !stopping) {
            need_scan_after_done = false;
            bd_wifi_scan();
        } else {
            notify();
        }
    }
}

static void read_channel(void)
{
    int fd = channel;
    if (fd < 0)
        return;
    char buf[1024];
    for (;;) {
        if (channel != fd)
            return;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            for (ssize_t i = 0; i < n; ++i) {
                if (channel != fd)
                    return;
                if (buf[i] == '\n') {
                    rx_line[rx_len] = '\0';
                    if (!rx_overflow)
                        handle_line();
                    rx_len = 0;
                    rx_overflow = false;
                } else if (buf[i] != '\r') {
                    if (rx_len < sizeof(rx_line) - 1)
                        rx_line[rx_len++] = buf[i];
                    else
                        rx_overflow = true;
                }
            }
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return;
        }
    }
}

static bool launch_radio(bool scan_on_ready)
{
    if (!script_path[0] || access(script_path, X_OK) != 0) {
        snprintf(status_msg, sizeof(status_msg), "bd_wifi.sh tidak ditemukan");
        notify();
        return false;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
        return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);
        if (sv[1] != 0)
            dup2(sv[1], 0);
        if (sv[1] != 1)
            dup2(sv[1], 1);
        if (sv[1] > 1)
            close(sv[1]);
        else
            fcntl(sv[1], F_SETFD, 0);
        close(sv[0]);
        int logfd = open("/tmp/sdcard/bitdisc_wifi.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (logfd >= 0) {
            dup2(logfd, 2);
            if (logfd > 2)
                close(logfd);
        }
        char *args[] = {"/bin/sh", script_path, NULL};
        execv("/bin/sh", args);
        _exit(127);
    }
    close(sv[1]);
    int flags = fcntl(sv[0], F_GETFL, 0);
    if (flags >= 0)
        fcntl(sv[0], F_SETFL, flags | O_NONBLOCK);
    child_pid = pid;
    channel = sv[0];
    stopping = false;
    timed_out = false;
    want_scan_on_ready = scan_on_ready;
    need_scan_after_done = false;
    rx_len = 0;
    rx_overflow = false;
    tx_len = 0;
    set_busy(true);
    return true;
}

void bd_wifi_init(const char *app_dir, void (*changed)(void))
{
    on_change = changed;
    snprintf(script_path, sizeof(script_path), "%s/bd_wifi.sh", app_dir ? app_dir : "");
}

void bd_wifi_auto_start(void)
{
    if (child_pid)
        return;
    if (launch_radio(false)) {
        snprintf(status_msg, sizeof(status_msg), "Connecting saved Wi-Fi...");
        notify();
    }
}

void bd_wifi_start_and_scan(void)
{
    if (!child_pid) {
        if (launch_radio(true)) {
            snprintf(status_msg, sizeof(status_msg), "Starting Wi-Fi...");
            notify();
        }
    } else if (!busy && !stopping) {
        bd_wifi_scan();
    } else if (!stopping && entry_count == 0) {
        need_scan_after_done = true;
    }
}

void bd_wifi_signal_stop(void)
{
    if (child_pid > 0) {
        kill(-child_pid, SIGTERM);
        stopping = true;
        op_started_ms = now_ms();
    }
}

void bd_wifi_stop(void)
{
    if (!child_pid)
        return;
    stop_radio("Off");
    uint64_t t0 = now_ms();
    while (child_pid) {
        bd_wifi_poll();
        if (!child_pid)
            break;
        if (now_ms() - op_started_ms >= WIFI_STOP_MS || now_ms() - t0 >= WIFI_STOP_MS) {
            kill(-child_pid, SIGKILL);
            while (waitpid(child_pid, NULL, 0) < 0 && errno == EINTR)
                ;
            if (channel >= 0) {
                close(channel);
                channel = -1;
            }
            child_pid = 0;
            tx_len = 0;
            connected_bssid[0] = '\0';
            entry_count = 0;
            stopping = false;
            set_busy(false);
            break;
        }
        usleep(10000);
    }
}

void bd_wifi_poll(void)
{
    if (!child_pid)
        return;
    flush_tx();
    read_channel();
    uint64_t elapsed = now_ms() - op_started_ms;
    if (stopping && elapsed >= WIFI_STOP_MS) {
        kill(-child_pid, SIGKILL);
    } else if (!stopping && busy && elapsed >= WIFI_TIMEOUT_MS) {
        timed_out = true;
        stop_radio("Wi-Fi timeout");
    }
    pid_t done = waitpid(child_pid, NULL, WNOHANG);
    if (!done || (done < 0 && errno == EINTR))
        return;
    read_channel();
    if (channel >= 0) {
        close(channel);
        channel = -1;
    }
    child_pid = 0;
    tx_len = 0;
    connected_bssid[0] = '\0';
    entry_count = 0;
    set_busy(false);
    if (stopping && !timed_out)
        snprintf(status_msg, sizeof(status_msg), "Off");
    stopping = false;
    notify();
}

int bd_wifi_fd(void) { return channel; }
bool bd_wifi_running(void) { return child_pid > 0 && !stopping; }
bool bd_wifi_busy(void) { return busy; }
bool bd_wifi_connected(void) { return child_pid > 0 && !stopping && connected_bssid[0] != '\0'; }
const char *bd_wifi_connected_bssid(void) { return connected_bssid; }
const char *bd_wifi_status(void) { return status_msg; }
int bd_wifi_count(void) { return entry_count; }
const bd_wifi_entry *bd_wifi_at(int i) { return (i >= 0 && i < entry_count) ? &entries[i] : NULL; }

bool bd_wifi_is_saved(const bd_wifi_entry *e)
{
    if (!e || strcmp(e->security, "WPA/WPA2") != 0)
        return false;
    char file[180];
    snprintf(file, sizeof(file), PROFILE_DIR "/wifi-%s", e->ssid_hex);
    return access(file, F_OK) == 0;
}

bool bd_wifi_scan(void)
{
    if (!send_cmd("scan", NULL, NULL))
        return false;
    entry_count = 0;
    snprintf(status_msg, sizeof(status_msg), "Scanning...");
    notify();
    return true;
}

bool bd_wifi_connect(int idx, const char *password)
{
    const bd_wifi_entry *e = bd_wifi_at(idx);
    if (!e || busy || !child_pid || stopping)
        return false;
    const char *pw = password ? password : "";
    bool recall = (strcmp(e->security, "WPA/WPA2") == 0 && bd_wifi_is_saved(e) && !pw[0]);
    if (send_cmd(recall ? "recall" : "connect", e, pw)) {
        snprintf(status_msg, sizeof(status_msg), "Connecting...");
        notify();
        return true;
    }
    return false;
}

bool bd_wifi_disconnect(void)
{
    if (!child_pid || busy || stopping || !connected_bssid[0])
        return false;
    bd_wifi_entry tmp;
    memset(&tmp, 0, sizeof(tmp));
    snprintf(tmp.address, sizeof(tmp.address), "%s", connected_bssid);
    if (send_cmd("disconnect", &tmp, NULL)) {
        snprintf(status_msg, sizeof(status_msg), "Disconnecting...");
        notify();
        return true;
    }
    return false;
}

bool bd_wifi_forget(int idx)
{
    const bd_wifi_entry *e = bd_wifi_at(idx);
    if (!e || busy || !child_pid || stopping)
        return false;
    if (send_cmd("forget", e, NULL)) {
        snprintf(status_msg, sizeof(status_msg), "Menghapus...");
        notify();
        return true;
    }
    return false;
}
