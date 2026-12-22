#!/usr/bin/env bash
# Clean up residual hns5 SEC runtime state left by abnormal exits (Ctrl+C, crash).
#
# What this cleans:
#   1. Owner lock file: the lock file itself is never unlinked or modified;
#      cleanup only checks that no live process holds its flock.
#   2. HugeTLB pool files (default /mnt/huge32m/hns5-engine.pool, or HNS5_ENGINE_POOL_FILE)
#   3. Optional: DPDK runtime state (--full flag: /var/run/dpdk/rte/*)
#   4. Optional: EAL hugepage files (--hugepages flag, or via --full):
#      /dev/hugepages-32M/rtemap_* etc. These matter when a previous run left
#      hugepage files behind: they keep the pages allocated, so they must be
#      removed when the pool size changes or when a clean slate is wanted.
#
# Usage:
#   ./hns5_clean.sh              # show current state (READ-ONLY, the default)
#   ./hns5_clean.sh --status     # same as above
#   ./hns5_clean.sh --clean      # remove the pool file (lock file kept)
#   ./hns5_clean.sh --hugepages  # the above + EAL hugepage files (rtemap_*)
#   ./hns5_clean.sh --full       # the above + DPDK runtime state
#
# Removing the pool file forces a fresh pool next run, so it is never the default;
# cleaning refuses while the owner lock is held and keeps the lock file inode.

set -euo pipefail

OWNER_LOCK="/run/hns5-bmu/bmu0.owner"
DEFAULT_POOL="/mnt/huge32m/hns5-engine.pool"
POOL_FILE="${HNS5_ENGINE_POOL_FILE:-$DEFAULT_POOL}"
DPDK_RUNTIME="/var/run/dpdk/rte"
HNS5_HUGE_DIR="${HNS5_HUGE_DIR:-/dev/hugepages-32M}"

log()  { echo "[hns5-clean] $*"; }
warn() { echo "[hns5-clean] WARNING: $*" >&2; }

show_status() {
    log "=== current state ==="
    for f in "$OWNER_LOCK" "$POOL_FILE"; do
        if [ -e "$f" ]; then
            local sz
            sz=$(stat -c%s "$f" 2>/dev/null || echo "?")
            log "  [exists] $f (size=${sz}B)"
        else
            log "  [absent] $f"
        fi
    done
    if [ -d "$DPDK_RUNTIME" ]; then
        local n
        n=$(find "$DPDK_RUNTIME" -type f 2>/dev/null | wc -l)
        log "  [exists] $DPDK_RUNTIME ($n files)"
    else
        log "  [absent] $DPDK_RUNTIME"
    fi
    if [ -d "$HNS5_HUGE_DIR" ]; then
        local n sz
        n=$(find "$HNS5_HUGE_DIR" -maxdepth 1 -name 'rtemap_*' 2>/dev/null | wc -l)
        sz=$(du -sh "$HNS5_HUGE_DIR" 2>/dev/null | awk '{print $1}')
        log "  [hugepage files] $HNS5_HUGE_DIR: $n rtemap_* file(s), $sz in use"
    else
        log "  [hugepage dir] $HNS5_HUGE_DIR not present"
    fi
    log "=== hugepages ==="
    if [ -d /sys/kernel/mm/hugepages/hugepages-32768kB ]; then
        grep . /sys/kernel/mm/hugepages/hugepages-32768kB/* 2>/dev/null | \
            sed 's/.*hugepages-32768kB\//  /' | sed 's/:/ = /' || true
    else
        log "  32768kB hugepages not supported on this kernel"
    fi
}

do_clean() {
    log "cleaning hns5 residual state..."
    local cleaned=0
    local owner_locked=0

    # Hold the flock for the whole cleanup so no driver starts during removal;
    # the lock file stays on disk (unlinking it splits the lock across inodes).
    if [ -e "$OWNER_LOCK" ]; then
        exec 9<>"$OWNER_LOCK"
        if ! flock -n 9; then
            warn "$OWNER_LOCK is held by a live process; refusing to clean"
            warn "stop the running hns5 process first"
            exec 9>&-
            exit 1
        fi
        owner_locked=1
        log "  $OWNER_LOCK not held (lock file kept)"
    fi

    # pool file
    local pool_dir
    pool_dir=$(dirname "$POOL_FILE")
    if [ -e "$POOL_FILE" ]; then
        rm -f "$POOL_FILE"
        log "  removed $POOL_FILE"
        cleaned=1
    fi
    # also clean default pool if env overridden and default still has residue
    if [ "$POOL_FILE" != "$DEFAULT_POOL" ] && [ -e "$DEFAULT_POOL" ]; then
        rm -f "$DEFAULT_POOL"
        log "  removed $DEFAULT_POOL (default pool residue)"
        cleaned=1
    fi

    if [ "${1:-}" = "--hugepages" ] || [ "${1:-}" = "--full" ]; then
        if [ -d "$HNS5_HUGE_DIR" ]; then
            local n
            n=$(find "$HNS5_HUGE_DIR" -maxdepth 1 -name 'rtemap_*' 2>/dev/null | wc -l)
            if [ "$n" != 0 ]; then
                warn "removing $n EAL hugepage file(s) from $HNS5_HUGE_DIR" \
                     "(only safe when no DPDK process using them is running)"
                find "$HNS5_HUGE_DIR" -maxdepth 1 -name 'rtemap_*' -delete
                log "  removed $n rtemap_* file(s)"
                cleaned=1
            fi
        fi
    fi

    if [ "${1:-}" = "--full" ]; then
        if [ -d "$DPDK_RUNTIME" ]; then
            rm -rf "$DPDK_RUNTIME"
            log "  removed $DPDK_RUNTIME"
            cleaned=1
        fi
    fi

    if [ "$owner_locked" = 1 ]; then
        exec 9>&-
    fi

    if [ "$cleaned" = 1 ]; then
        log "done: residual state cleaned"
    else
        log "done: nothing to clean"
    fi
}

case "${1:---status}" in
    --status) show_status ;;
    --hugepages) do_clean --hugepages; show_status ;;
    --full)   do_clean --full; show_status ;;
    --clean|'') do_clean; show_status ;;
    *) echo "Usage: $0 [--status|--clean|--hugepages|--full]"; exit 1 ;;
esac
