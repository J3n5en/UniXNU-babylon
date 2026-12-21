#!/bin/zsh
# Xiaomi MIX Fold 3 (babylon) native 5G cellular virtual Ethernet (en1) helper
# Uses native macOS networksetup so configd / mDNSResponder / Safari automatically
# fail over to 5G when Wi-Fi is turned off, and cleanly restore Wi-Fi priority.
set -euo pipefail

SYSCTL="kern.unixnu_babylon_modem"
CELL_MAC="02:58:70:ba:b1:01"
STATE_DEF_FLAG="/tmp/babylon-5g-default-active"

run_priv() {
    if (( EUID == 0 )); then
        "$@"
    else
        sudo "$@"
    fi
}

get_status() {
    /usr/sbin/sysctl -n "$SYSCTL"
}

find_cell_if() {
    local cur=""
    /sbin/ifconfig -a | while IFS= read -r line; do
        if [[ "$line" == [a-z]*:* ]]; then
            cur="${line%%:*}"
        elif [[ "$line" == *"ether $CELL_MAC"* ]]; then
            echo "$cur"
            return 0
        fi
    done
}

# Find macOS SystemConfiguration network service name bound to device (immune to renamed services)
find_service_for_dev() {
    local dev="$1"
    local cur=""
    /usr/sbin/networksetup -listnetworkserviceorder 2>/dev/null | while IFS= read -r line; do
        if [[ "$line" =~ '^\([0-9*]+\) (.+)$' ]]; then
            cur="${match[1]}"
        elif [[ "$line" == *"Device: $dev)"* ]] && [[ -n "$cur" ]]; then
            echo "$cur"
            return 0
        fi
    done
}

list_other_services() {
    local exclude="$1"
    local line
    while IFS= read -r line; do
        if [[ -n "$line" && "$line" != "$exclude" ]]; then
            echo "$line"
        fi
    done < <(/usr/sbin/networksetup -listnetworkserviceorder 2>/dev/null | /usr/bin/sed -nE 's/^\([0-9*]+\) //p' || true)
    return 0
}

extract_kv() {
    local line="$1" key="$2"
    print -r -- "$line" | /usr/bin/sed -nE "s/.*[[:space:]]${key}=([^[:space:]]+).*/\1/p"
}

cmd_status() {
    local st
    st="$(get_status)"
    echo "$st"
    local iface
    iface="$(find_cell_if || true)"
    if [[ -n "$iface" ]]; then
        local svc
        svc="$(find_service_for_dev "$iface" || true)"
        echo "NIC: $iface ($CELL_MAC)  Service: ${svc:-<unregistered>}"
        /sbin/ifconfig "$iface" | /usr/bin/sed 's/^/  /'
    fi
}

cmd_query() {
    run_priv /usr/sbin/sysctl -w "${SYSCTL}=query" >/dev/null
    sleep 1
    get_status
}

cmd_boot() {
    local st
    st="$(get_status)"
    if [[ "$st" != *"st=12 "* ]]; then
        echo "[1/4] Cold-booting MPSS (RO RMTFS/TFTP)..."
        run_priv /usr/sbin/sysctl -w "${SYSCTL}=boot" >/dev/null
        for _ in {1..30}; do
            st="$(get_status)"
            if [[ "$st" == *"st=12 "* ]]; then
                break
            fi
            sleep 1
        done
    fi
    if [[ "$st" != *"dp=1"* ]]; then
        echo "[2/4] Setting up SM8550 IPA v5.5 + GSI v5.0..."
        run_priv /usr/sbin/sysctl -w "${SYSCTL}=ipasetup" >/dev/null
        for _ in {1..10}; do
            st="$(get_status)"
            [[ "$st" == *"dp=1"* ]] && break
            sleep 1
        done
    fi
    if [[ "$st" != *"q=1/1/1/1"* ]]; then
        echo "[3/4] Running 4-way IPA QMI handshake..."
        run_priv /usr/sbin/sysctl -w "${SYSCTL}=ipaqmi" >/dev/null
        for _ in {1..10}; do
            st="$(get_status)"
            [[ "$st" == *"q=1/1/1/1"* ]] && break
            sleep 1
        done
    fi
    echo "[4/4] Bringing radio Online and waiting for cellular registration..."
    run_priv /usr/sbin/sysctl -w "${SYSCTL}=online" >/dev/null
    for _ in {1..30}; do
        run_priv /usr/sbin/sysctl -w "${SYSCTL}=query" >/dev/null
        st="$(get_status)"
        if [[ "$st" == *"nas=1("* ]]; then
            echo "Registered: $st"
            return 0
        fi
        sleep 1
    done
    echo "WARN: Radio not yet registered (nas!=1): $st" >&2
}

ensure_cell_service() {
    local iface="$1"
    local svc
    svc="$(find_service_for_dev "$iface" || true)"
    if [[ -z "$svc" ]]; then
        run_priv /usr/sbin/networksetup -detectnewhardware >/dev/null 2>&1 || true
        sleep 1
        svc="$(find_service_for_dev "$iface" || true)"
    fi
    if [[ -z "$svc" ]]; then
        svc="Babylon 5G"
        run_priv /usr/sbin/networksetup -createnetworkservice "$svc" "$iface" >/dev/null 2>&1 || true
    fi
    echo "$svc"
}

cmd_route_5g() {
    local iface svc
    iface="$(find_cell_if || true)"
    if [[ -z "$iface" ]]; then
        echo "ERROR: 5G interface not found" >&2
        exit 1
    fi
    svc="$(ensure_cell_service "$iface")"
    local -a others
    others=("${(@f)$(list_other_services "$svc")}")
    if (( ${#others[@]} > 0 )) && [[ -n "${others[1]}" ]]; then
        run_priv /usr/sbin/networksetup -ordernetworkservices "$svc" "${others[@]}" >/dev/null 2>&1 || true
    fi
    print -r -- "$iface" > "$STATE_DEF_FLAG"
    echo "Primary network service set to 5G ($svc / $iface)"
}

cmd_route_wifi() {
    local iface svc
    iface="$(find_cell_if || true)"
    svc=""
    [[ -n "$iface" ]] && svc="$(find_service_for_dev "$iface" || true)"
    if [[ -n "$svc" ]]; then
        local -a others
        others=("${(@f)$(list_other_services "$svc")}")
        if (( ${#others[@]} > 0 )) && [[ -n "${others[1]}" ]]; then
            run_priv /usr/sbin/networksetup -ordernetworkservices "${others[@]}" "$svc" >/dev/null 2>&1 || true
        fi
    fi
    /bin/rm -f "$STATE_DEF_FLAG"
    echo "Primary network service restored to Wi-Fi (5G remains automatic failover when Wi-Fi is off)"
}

cmd_dial() {
    local apn="" set_default=0
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --default-route) set_default=1 ;;
            *) apn="$1" ;;
        esac
        shift
    done
    local st
    st="$(get_status)"
    if [[ "$st" != *"hdl=0 "* ]] && [[ "$st" != *"ip=- "* ]] && [[ -z "$apn" ]]; then
        echo "Already dialed: $st"
    else
        if [[ -n "$apn" ]]; then
            run_priv /usr/sbin/sysctl -w "${SYSCTL}=dial:${apn}" >/dev/null
        else
            run_priv /usr/sbin/sysctl -w "${SYSCTL}=dial" >/dev/null
        fi
        for _ in {1..20}; do
            st="$(get_status)"
            if [[ "$st" == *"note=dial_ok"* ]] || [[ "$st" == *"wds_err="* ]]; then
                break
            fi
            sleep 1
        done
        echo "$st"
    fi
    local ip gw mask dns mtu iface svc
    ip="$(extract_kv "$st" ip)"
    gw="$(extract_kv "$st" gw)"
    mask="$(extract_kv "$st" mask)"
    dns="$(extract_kv "$st" dns)"
    mtu="$(extract_kv "$st" mtu)"
    iface="$(find_cell_if || true)"
    if [[ -z "$iface" ]]; then
        echo "ERROR: cellular NIC ($CELL_MAC) not found in ifconfig" >&2
        exit 1
    fi
    if [[ -z "$ip" || "$ip" == "-" ]]; then
        echo "ERROR: WDS did not return an IPv4 address" >&2
        exit 1
    fi
    [[ -z "$mask" || "$mask" == "-" ]] && mask="255.255.255.0"
    [[ -z "$mtu" || "$mtu" == "0" ]] && mtu="1400"
    [[ -z "$gw" || "$gw" == "-" ]] && gw="$ip"

    svc="$(ensure_cell_service "$iface")"
    echo "Configuring native macOS service '$svc' ($iface): ip=$ip mask=$mask gw=$gw dns=$dns mtu=$mtu"

    # Register with macOS configd/SystemConfiguration so Wi-Fi disconnect seamlessly fails over to 5G!
    run_priv /usr/sbin/networksetup -setnetworkserviceenabled "$svc" on >/dev/null 2>&1 || true
    run_priv /usr/sbin/networksetup -setv6off "$svc" >/dev/null 2>&1 || true
    run_priv /usr/sbin/networksetup -setmanual "$svc" "$ip" "$mask" "$gw" >/dev/null
    if [[ -n "$dns" && "$dns" != "-" ]]; then
        run_priv /usr/sbin/networksetup -setdnsservers "$svc" "$dns" 223.5.5.5 114.114.114.114 >/dev/null
    else
        run_priv /usr/sbin/networksetup -setdnsservers "$svc" 223.5.5.5 114.114.114.114 >/dev/null
    fi
    run_priv /sbin/ifconfig "$iface" mtu "$mtu" up >/dev/null 2>&1 || true

    # Wait for macOS IPConfiguration RFC 5227 DAD to finish publishing en1 (typically ~1.5-2.5s)
    local if_out=""
    for _ in {1..12}; do
        if_out="$(/sbin/ifconfig "$iface" 2>/dev/null || true)"
        if [[ "$if_out" == *"inet $ip "* ]]; then
            break
        fi
        sleep 0.5
    done
    run_priv /sbin/ifconfig "$iface" mtu "$mtu" >/dev/null 2>&1 || true

    if (( set_default )); then
        cmd_route_5g
    else
        cmd_route_wifi >/dev/null 2>&1 || true
    fi
    /sbin/ifconfig "$iface"
}

cmd_up() {
    cmd_boot
    cmd_dial "$@"
}

cmd_down() {
    local iface svc
    iface="$(find_cell_if || true)"
    if [[ -n "$iface" ]]; then
        svc="$(find_service_for_dev "$iface" || true)"
        if [[ -n "$svc" ]]; then
            run_priv /usr/sbin/networksetup -setnetworkserviceenabled "$svc" off >/dev/null 2>&1 || true
        fi
    fi
    /bin/rm -f "$STATE_DEF_FLAG"
    run_priv /usr/sbin/sysctl -w "${SYSCTL}=hangup" >/dev/null || true
    if [[ -n "$iface" ]]; then
        run_priv /sbin/ifconfig "$iface" down >/dev/null 2>&1 || true
    fi
    sleep 1
    get_status
}

cmd_stop() {
    cmd_down >/dev/null 2>&1 || true
    run_priv /usr/sbin/sysctl -w "${SYSCTL}=stop" >/dev/null
    sleep 1
    get_status
}

case "${1:-status}" in
    status)      cmd_status ;;
    query)       cmd_query ;;
    boot)        cmd_boot ;;
    dial)        shift; cmd_dial "$@" ;;
    up)          shift; cmd_up "$@" ;;
    route-5g)    cmd_route_5g ;;
    route-wifi)  cmd_route_wifi ;;
    down|hangup) cmd_down ;;
    stop)        cmd_stop ;;
    *)           echo "Usage: $0 {status|query|up [apn] [--default-route]|route-5g|route-wifi|down|stop}" >&2; exit 2 ;;
esac
