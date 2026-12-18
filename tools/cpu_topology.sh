#!/bin/bash
# Detects Apple Silicon P-core / E-core topology and splits workloads:
#   - Game workers (Wine WINE_CPU_TOPOLOGY): 100% of P-cores, 0 E-cores
#   - E-core cluster (QOS_CLASS_BACKGROUND): background shader/PSO compile,
#     async PSO manifest prewarm, memory/residency housekeeping & diag I/O
set -euo pipefail

SYSCTL=/usr/sbin/sysctl
[ -x "$SYSCTL" ] || SYSCTL=sysctl

read_sysctl_int() {
    local val
    val=$("$SYSCTL" -n "$1" 2>/dev/null || echo 0)
    case "$val" in
        ''|*[!0-9]*) echo 0 ;;
        *) echo "$val" ;;
    esac
}

CHIP=$("$SYSCTL" -n machdep.cpu.brand_string 2>/dev/null || uname -m)
TOTAL_CORES=$(read_sysctl_int hw.logicalcpu)
[ "$TOTAL_CORES" -gt 0 ] || TOTAL_CORES=$(read_sysctl_int hw.ncpu)
[ "$TOTAL_CORES" -gt 0 ] || TOTAL_CORES=4

P_CORES=$(read_sysctl_int hw.perflevel0.physicalcpu)
E_CORES=$(read_sysctl_int hw.perflevel1.physicalcpu)
if [ "$P_CORES" -le 0 ]; then
    P_CORES=$(read_sysctl_int hw.physicalcpu)
    [ "$P_CORES" -gt 0 ] || P_CORES=$TOTAL_CORES
    E_CORES=0
fi

HYBRID=0
if [ "$E_CORES" -gt 0 ] && [ "$P_CORES" -gt 0 ] && [ "$P_CORES" -lt "$TOTAL_CORES" ]; then
    HYBRID=1
fi

MODE="status"
CORES_ARG="${D3D12METAL_CORES:-auto}"
PSO_QOS_ARG=""
WATCH_PID=""
FORCE=0

usage() {
    cat <<'EOF'
Usage: cpu_topology.sh [--status | --env | --json | --pin-helpers <pid>] [--cores auto|all|N] [--pso-qos auto|bg|utility|fast] [--force]

Automatically detects Apple Silicon P-cores and E-cores:
  - Exposes 100% of P-cores (and 0 E-cores) to Windows game workers via WINE_CPU_TOPOLOGY
  - Assigns the E-core cluster to Tessera background shader compilation, PSO manifest prewarm,
    memory/residency housekeeping, diagnostic I/O (QOS_CLASS_BACKGROUND), and Wine system helpers

Options:
  --status            Print human-readable CPU split summary (default)
  --env               Print shell export statements for `eval "$(cpu_topology.sh --env)"`
  --json              Print machine-readable JSON topology summary
  --pin-helpers <pid> Pin harmless Wine system helpers (services, winedevice, plugplay, svchost,
                      rpcss, explorer, conhost) to E-cores via taskpolicy -b while <pid> runs
  --cores <mode>      auto (all P-cores, default), all (P+E), or explicit integer <N>
  --pso-qos <mode>    Override D3D12MTL_PSO_QOS (auto|bg|utility|fast)
  --force             Override pre-existing WINE_CPU_TOPOLOGY / D3D12MTL_* env vars
  -h, --help          Show this help message
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --status) MODE="status" ;;
        --env) MODE="env" ;;
        --json) MODE="json" ;;
        --pin-helpers)
            MODE="pin_helpers"
            shift
            WATCH_PID="${1:-}"
            ;;
        --pin-helpers=*)
            MODE="pin_helpers"
            WATCH_PID="${1#--pin-helpers=}"
            ;;
        --cores)
            shift
            CORES_ARG="${1:-auto}"
            ;;
        --cores=*)
            CORES_ARG="${1#--cores=}"
            ;;
        --pso-qos)
            shift
            PSO_QOS_ARG="${1:-auto}"
            ;;
        --pso-qos=*)
            PSO_QOS_ARG="${1#--pso-qos=}"
            ;;
        --force) FORCE=1 ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "cpu_topology.sh: unknown option: $1" >&2
            exit 2
            ;;
    esac
    shift
done

GAME_CORES=""
GAME_POLICY="all"

case "$CORES_ARG" in
    auto|"")
        if [ "$HYBRID" = 1 ] && [ "$P_CORES" -ge 2 ]; then
            GAME_CORES="$P_CORES"
            GAME_POLICY="pcores_only"
        else
            GAME_CORES=""
            GAME_POLICY="all"
        fi
        ;;
    all|0)
        GAME_CORES=""
        GAME_POLICY="all"
        ;;
    *[!0-9]*)
        echo "cpu_topology.sh: invalid --cores value '$CORES_ARG' (expected auto, all, or integer)" >&2
        exit 2
        ;;
    *)
        if [ "$CORES_ARG" -ge 1 ] && [ "$CORES_ARG" -lt "$TOTAL_CORES" ]; then
            GAME_CORES="$CORES_ARG"
            GAME_POLICY="manual"
        else
            GAME_CORES=""
            GAME_POLICY="all"
        fi
        ;;
esac

if [ "$E_CORES" -gt 0 ]; then
    ECORE_WORKERS="$E_CORES"
else
    ECORE_WORKERS=2
fi

pin_wine_helpers_once() {
    local tp=/usr/sbin/taskpolicy
    [ -x "$tp" ] || return 0
    local myuid
    myuid=$(id -u)
    local pid cmd
    while read -r pid cmd; do
        [ -n "$pid" ] || continue
        case "$cmd" in
            *services.exe*|*winedevice.exe*|*plugplay.exe*|*svchost.exe*|*rpcss.exe*|*explorer.exe*|*conhost.exe*|*tabtip.exe*|*start.exe*|*wineboot.exe*)
                "$tp" -b -p "$pid" >/dev/null 2>&1 || true
                ;;
        esac
    done < <(ps -u "$myuid" -o pid=,args= 2>/dev/null || true)
}

case "$MODE" in
    pin_helpers)
        [ "$HYBRID" = 1 ] || exit 0
        [ "${D3D12MTL_ECORE_HOUSEKEEPING:-1}" != 0 ] || exit 0
        for _delay in 1.5 3.0 6.0; do
            if [ -n "$WATCH_PID" ] && ! kill -0 "$WATCH_PID" 2>/dev/null; then
                exit 0
            fi
            sleep "$_delay"
            if [ -n "$WATCH_PID" ] && ! kill -0 "$WATCH_PID" 2>/dev/null; then
                exit 0
            fi
            pin_wine_helpers_once
        done
        exit 0
        ;;
    env)
        if [ "$FORCE" = 1 ] || [ -z "${WINE_CPU_TOPOLOGY+x}" ]; then
            if [ -n "$GAME_CORES" ]; then
                printf 'export WINE_CPU_TOPOLOGY=%s\n' "$GAME_CORES"
            elif [ "$FORCE" = 1 ]; then
                printf 'unset WINE_CPU_TOPOLOGY\n'
            fi
        fi
        if [ "$FORCE" = 1 ] || [ -z "${D3D12MTL_PSO_ECORE_WORKERS+x}" ]; then
            printf 'export D3D12MTL_PSO_ECORE_WORKERS=%s\n' "$ECORE_WORKERS"
        fi
        if [ "$FORCE" = 1 ] || [ -z "${D3D12MTL_ECORE_HOUSEKEEPING+x}" ]; then
            printf 'export D3D12MTL_ECORE_HOUSEKEEPING=1\n'
        fi
        if [ -n "$PSO_QOS_ARG" ]; then
            printf 'export D3D12MTL_PSO_QOS=%s\n' "$PSO_QOS_ARG"
        fi
        ;;
    json)
        printf '{"chip":"%s","total_cores":%d,"p_cores":%d,"e_cores":%d,"hybrid":%s,"policy":"%s","wine_cpu_topology":%s,"ecore_workers":%d,"ecore_housekeeping":true}\n' \
            "$(printf '%s' "$CHIP" | sed 's/"/\\"/g')" \
            "$TOTAL_CORES" "$P_CORES" "$E_CORES" \
            "$([ "$HYBRID" = 1 ] && echo true || echo false)" \
            "$GAME_POLICY" \
            "$([ -n "$GAME_CORES" ] && echo "$GAME_CORES" || echo null)" \
            "$ECORE_WORKERS"
        ;;
    status)
        echo "CPU:              $CHIP ($TOTAL_CORES logical: ${P_CORES}P + ${E_CORES}E)"
        if [ -n "$GAME_CORES" ]; then
            if [ "$GAME_POLICY" = "pcores_only" ]; then
                echo "Game Workers:     WINE_CPU_TOPOLOGY=$GAME_CORES (100% P-cores, 0 E-cores)"
            else
                echo "Game Workers:     WINE_CPU_TOPOLOGY=$GAME_CORES (manual override)"
            fi
        else
            echo "Game Workers:     all $TOTAL_CORES cores (unrestricted)"
        fi
        if [ "$HYBRID" = 1 ]; then
            echo "E-Core Offload:   $ECORE_WORKERS E-core worker(s) (QOS_CLASS_BACKGROUND)"
            echo "  - Background shader/PSO compile (D3D12MTL_PSO_ECORE_WORKERS=$ECORE_WORKERS, adaptive Burst on loading)"
            echo "  - Async PSO manifest prewarm, memory/residency housekeeping & diagnostic I/O (D3D12MTL_ECORE_HOUSEKEEPING=1)"
        else
            echo "E-Core Offload:   non-hybrid CPU (background workers=$ECORE_WORKERS, QOS_CLASS_BACKGROUND)"
        fi
        echo "Shell usage:      eval \"\$($(basename "$0") --env)\""
        ;;
esac
