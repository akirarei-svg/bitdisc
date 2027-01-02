#!/bin/sh
# Snowsky Disc Wi-Fi session helper for BitDisc (LF line endings required).
export LC_ALL=C
umask 077
helper=$(dirname "$0")/bitdisc-backend

emit() { printf '%s\t%s\n' "$1" "$2"; }
fail() { emit STATUS "$*"; exit 1; }
stop_child() {
    [ -n "$1" ] || return 0
    kill "$1" 2>/dev/null
    wait "$1" 2>/dev/null
}
run() {
    "$@" </dev/null &
    command_pid=$!
    wait "$command_pid"
    rc=$?
    command_pid=
    return "$rc"
}
wifi() { run wpa_cli -p "$work_dir" -i wlan0 "$@"; }
header() { printf 'ctrl_interface=%s\nupdate_config=0\n' "$work_dir"; }
write_saved_conf() {
    stock_conf=/usr/data/wpa_supplicant.conf
    profile_dir=/tmp/sdcard/bitdisc_profile
    {
        header
        for f in "$profile_dir"/wifi-*; do
            [ -r "$f" ] || continue
            s_hex=${f##*/wifi-}
            case "$s_hex" in ''|*[!0-9a-f]*) continue ;; esac
            [ "$(( ${#s_hex} % 2 ))" -eq 0 ] && [ "${#s_hex}" -le 64 ] || continue
            k=$(tr -d '\r\n ' < "$f")
            [ "${#k}" -eq 64 ] || continue
            case "$k" in *[!0-9a-fA-F]*) continue ;; esac
            printf 'network={\nssid=%s\nscan_ssid=1\nkey_mgmt=WPA-PSK\npsk=%s\npriority=10\n}\n' "$s_hex" "$k"
        done
        if [ -r "$stock_conf" ]; then
            tr -d '\r' < "$stock_conf" | awk '
                /^[ \t]*country=/ && !inside { print }
                /^[ \t]*network[ \t]*=[ \t]*\{/ { inside = 1 }
                inside && !/^[ \t]*disabled[ \t]*=/ { print }
                inside && /^[ \t]*\}/ { inside = 0 }
                END { if (inside) print "}" }
            '
        fi
    } > "$conf"
}
has_ipv4_route() {
    ifconfig wlan0 2>/dev/null | grep -Eq 'inet (addr:)?[1-9][0-9]*\.' &&
        awk '$1 == "wlan0" && $2 == "00000000" { found = 1 } END { exit !found }' /proc/net/route 2>/dev/null
}
unlease() {
    if [ -n "$dhcp_pid" ]; then
        stop_child "$dhcp_pid"
        dhcp_pid=
        interface=wlan0 /usr/share/udhcpc/default.script deconfig >&2
    fi
    ip -4 addr flush dev wlan0 2>/dev/null >&2
    ip -4 route flush dev wlan0 2>/dev/null >&2
}
disconnect() {
    [ "$external_wifi" != yes ] || { emit STATUS 'Managed by DISC Wi-Fi'; return; }
    header > "$conf"
    wifi disconnect >&2
    unlease
    emit LINK ''
}
cleanup() {
    trap '' HUP INT TERM
    stop_child "$command_pid"
    if [ "$external_wifi" != yes ]; then
        if [ "$started" = yes ] || [ -n "$dhcp_pid" ]; then
            if [ -n "$dhcp_pid" ]; then
                stop_child "$dhcp_pid"
                dhcp_pid=
                interface=wlan0 /usr/share/udhcpc/default.script deconfig >&2
            fi
            if [ "$started" = yes ]; then
                ip -4 addr flush dev wlan0 2>/dev/null >&2
                ip -4 route flush dev wlan0 2>/dev/null >&2
            fi
        fi
        stop_child "$radio_pid"
        [ "$started" != yes ] || ifconfig wlan0 down
    fi
    rm -f "$work_dir/wlan0" "$conf" "$result"
    rmdir "$work_dir"
}
start() {
    [ -x /usr/share/udhcpc/default.script ] || fail 'Missing DHCP script'
    if pidof wpa_supplicant >/dev/null; then
        if has_ipv4_route; then
            external_wifi=yes
            emit LINK 'existing'
            emit STATUS 'Wi-Fi connected'
            return
        fi
        fail 'Wi-Fi already in use'
    fi
    run rfkill unblock wifi >&2 || fail 'Cannot unblock Wi-Fi'
    run ifconfig wlan0 up >&2 || fail 'Cannot enable wlan0'
    started=yes
    write_saved_conf
    wpa_supplicant -i wlan0 -c "$conf" </dev/null >&2 &
    radio_pid=$!
    n=0
    while [ "$n" -lt 10 ]; do
        kill -0 "$radio_pid" 2>/dev/null || fail 'Wi-Fi startup failed'
        wifi ping > "$result" 2>/dev/null && grep -qx PONG "$result" && return
        n=$((n+1))
        run sleep 1
    done
    fail 'Wi-Fi control unavailable'
}
scan() {
    if [ "$external_wifi" = yes ]; then
        if has_ipv4_route; then
            emit LINK 'existing'
            emit STATUS 'Using DISC Wi-Fi'
        else
            emit LINK ''
            emit STATUS 'DISC Wi-Fi lost - toggle Off/On'
        fi
        return
    fi
    wifi scan > "$result" 2>&1
    if grep -qx 'FAIL-BUSY' "$result"; then
        run sleep 1
        wifi scan > "$result" 2>&1 || true
    elif ! grep -qx 'OK' "$result"; then
        emit STATUS 'Scan failed'
        return
    fi
    rows=''
    t=0
    while [ "$t" -lt 6 ]; do
        run sleep 1
        t=$((t+1))
        if [ "$t" -lt 2 ]; then
            continue
        fi
        wifi scan_results > "$result" 2>&1 || continue
        rows=$(awk -F '\t' 'NR > 1 && NF == 5 && length($1) == 17 && length($5) {
            print "ROW\t" $1 "\t" $4 "\t" $5
            if (++count == 32) exit
        }' "$result")
        if [ -n "$rows" ] && [ "$t" -ge 3 ]; then
            break
        fi
    done
    if [ -n "$rows" ]; then
        printf '%s\n' "$rows"
        emit STATUS 'Select a network'
    else
        emit STATUS 'No scan results'
    fi
}
connect() {
    [ "$external_wifi" != yes ] || { emit STATUS 'Managed by DISC Wi-Fi'; return; }
    case "$ssid" in ''|*[!0-9a-f]*) emit STATUS 'Invalid SSID'; return ;; esac
    case "$address" in ??:??:??:??:??:??) ;; *) emit STATUS 'Invalid BSSID'; return ;; esac
    case "$address" in *[!0-9a-fA-F:]*) emit STATUS 'Invalid BSSID'; return ;; esac
    if [ "$(( ${#ssid} % 2 ))" -ne 0 ] || [ "${#ssid}" -gt 64 ]; then emit STATUS 'Invalid SSID'; return; fi
    if [ "${#password}" -eq 64 ]; then
        case "$password" in *[!0-9a-fA-F]*) emit STATUS 'Invalid Wi-Fi key'; return ;; esac
    elif [ -n "$password" ]; then
        case "$password" in *[![:print:]]*) emit STATUS 'Invalid password chars'; return ;; esac
        [ "${#password}" -ge 8 ] && [ "${#password}" -lt 64 ] || { emit STATUS 'Need 8-63 chars'; return; }
    fi
    key=
    if [ "$operation" = recall ]; then
        key=$("$helper" --recall "$ssid" </dev/null) || { emit STATUS 'Re-enter password'; return; }
    elif [ -n "$password" ]; then
        key=$(printf '%s' "$password" | "$helper" --derive "$ssid") ||
            { emit STATUS 'Invalid Wi-Fi key'; return; }
    fi
    password=
    unlease
    emit LINK ''
    {
        header
        printf 'network={\nssid=%s\nbssid=%s\n' "$ssid" "$address"
        if [ -z "$key" ]; then
            printf 'key_mgmt=NONE\n'
        else
            printf 'key_mgmt=WPA-PSK\npsk=%s\n' "$key"
        fi
        printf '}\n'
    } > "$conf"
    if wifi reconfigure > "$result" 2>&1 && grep -qx OK "$result"; then
        header > "$conf"
        wifi reconnect >&2
        n=0
        while [ "$n" -lt 20 ]; do
            wifi status > "$result" 2>&1
            if grep -qx 'wpa_state=COMPLETED' "$result" && grep -Fixq "bssid=$address" "$result"; then
                udhcpc -i wlan0 -f -n -t 6 -T 3 </dev/null >&2 &
                dhcp_pid=$!
                n=0
                while [ "$n" -lt 18 ] && kill -0 "$dhcp_pid" 2>/dev/null; do
                    if has_ipv4_route; then
                        message='Connected'
                        if [ "$operation" = connect ] && [ -n "$key" ]; then
                            printf '%s' "$key" | "$helper" --remember "$ssid" || message='Connected (unsaved)'
                        fi
                        key=
                        emit LINK "$address"
                        emit STATUS "$message"
                        return
                    fi
                    n=$((n+1))
                    run sleep 1
                done
                disconnect
                emit STATUS 'DHCP failed'
                return
            fi
            n=$((n+1))
            run sleep 1
        done
    fi
    disconnect
    emit STATUS 'Check Wi-Fi password'
}

auto_connect() {
    if [ "$external_wifi" = yes ]; then
        if has_ipv4_route; then
            emit LINK 'existing'
            emit STATUS 'Wi-Fi connected'
        else
            emit LINK ''
            emit STATUS 'DISC Wi-Fi lost - toggle Off/On'
        fi
        return
    fi
    if has_ipv4_route && wifi status > "$result" 2>&1 && grep -qx 'wpa_state=COMPLETED' "$result"; then
        bssid=$(awk -F= '/^bssid=/{print $2; exit}' "$result")
        emit LINK "${bssid:-connected}"
        emit STATUS 'Wi-Fi connected'
        return
    fi
    write_saved_conf
    if ! grep -q 'network=' "$conf"; then
        emit STATUS 'Open Wi-Fi to connect'
        return
    fi
    unlease
    emit LINK ''
    if ! wifi status > "$result" 2>&1 || ! grep -qx 'wpa_state=COMPLETED' "$result"; then
        wifi reconfigure > "$result" 2>&1 && grep -qx OK "$result" || { emit STATUS 'Saved Wi-Fi not in range'; return; }
        wifi scan >/dev/null 2>&1 || true
        wifi reconnect >&2
    fi
    attempt=0
    while [ "$attempt" -lt 2 ]; do
        n=0
        while [ "$n" -lt 15 ]; do
            wifi status > "$result" 2>&1
            if grep -qx 'wpa_state=COMPLETED' "$result"; then
                bssid=$(awk -F= '/^bssid=/{print $2; exit}' "$result")
                udhcpc -i wlan0 -f -n -t 6 -T 3 </dev/null >&2 &
                dhcp_pid=$!
                m=0
                while [ "$m" -lt 18 ] && kill -0 "$dhcp_pid" 2>/dev/null; do
                    if has_ipv4_route; then
                        emit LINK "${bssid:-connected}"
                        emit STATUS 'Wi-Fi connected'
                        return
                    fi
                    m=$((m+1))
                    run sleep 1
                done
                disconnect
                emit STATUS 'DHCP failed'
                return
            fi
            n=$((n+1))
            run sleep 1
        done
        attempt=$((attempt+1))
        if [ "$attempt" -lt 2 ]; then
            wifi scan >/dev/null 2>&1 || true
            wifi reconnect >&2
        fi
    done
    emit STATUS 'Saved Wi-Fi not in range'
}

if ps w | awk '/[m]q_player/ && !/[ \t]--app(-power)?([ \t]|$)/ { found = 1 } END { exit !found }'; then
    fail 'Launch from DISC menu'
fi
work_dir=$(mktemp -d /tmp/bitdisc.XXXXXX) || fail 'Cannot create session'
conf=$work_dir/wifi.conf
result=$work_dir/results
trap 'cleanup >&2' EXIT
trap 'exit 1' HUP INT TERM
start
emit READY ''
sep=$(printf '\t')
while IFS="$sep" read -r operation address ssid password; do
    case "$operation" in
        auto) auto_connect ;;
        scan) scan ;;
        connect|recall) connect ;;
        forget)
            if "$helper" --forget "$ssid" </dev/null; then
                emit STATUS 'Saved network forgotten'
            else
                emit STATUS 'Cannot forget network'
            fi ;;
        disconnect) disconnect; emit STATUS 'Disconnected' ;;
    esac
    key=
    password=
    emit DONE ''
done
