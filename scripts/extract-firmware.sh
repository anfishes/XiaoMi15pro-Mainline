#!/usr/bin/env bash
# Extract device-signed firmware READ-ONLY from Xiaomi 15 Pro stock partitions
# into /usr/lib/firmware/. NEVER writes to super, modem_a/b, modemfirmware_a/b,
# bluetooth_a/b, or persist.
set -euo pipefail

FW_QCOM="/usr/lib/firmware/qcom/sm8750/xiaomi/haotian"
mkdir -p "$FW_QCOM" /usr/lib/firmware/qca

wait_part() {
    local dev="$1"
    for _ in $(seq 1 50); do
        [[ -b "$dev" ]] && return 0
        sleep 0.2
    done
    return 1
}

# Detect active A/B slot from kernel cmdline (fallback to _a)
SLOT="_a"
if grep -q 'androidboot.slot_suffix=_b' /proc/cmdline 2>/dev/null; then
    SLOT="_b"
fi

mount_ro_copy() {
    local label="$1"
    local cb="$2"
    local dev="/dev/disk/by-partlabel/${label}${SLOT}"
    if ! wait_part "$dev"; then
        dev="/dev/disk/by-partlabel/${label}_a"
        wait_part "$dev" || return 1
    fi
    local mnt
    mnt="$(mktemp -d /tmp/haotian-fw-ro.XXXXXX)"
    if mount -o ro "$dev" "$mnt" 2>/dev/null; then
        "$cb" "$mnt" || true
        umount "$mnt" 2>/dev/null || true
    fi
    rmdir "$mnt" 2>/dev/null || true
}

copy_modem_a() {
    local mnt="$1"
    echo "==> Extracting ADSP / CDSP / IPA firmware from modem${SLOT}..."
    cp -a "$mnt"/image/adsp* "$FW_QCOM/" 2>/dev/null || true
    cp -a "$mnt"/image/cdsp* "$FW_QCOM/" 2>/dev/null || true
    cp -a "$mnt"/image/battmgr.jsn "$FW_QCOM/" 2>/dev/null || true
    cp -a "$mnt"/image/ipa_fws* "$FW_QCOM/" 2>/dev/null || true
    cp -a "$mnt"/image/fw_ipa_gsi* "$FW_QCOM/" 2>/dev/null || true
}

copy_modemfirmware() {
    local mnt="$1"
    echo "==> Extracting MPSS Modem firmware from modemfirmware${SLOT}..."
    cp -a "$mnt"/image/modem* "$FW_QCOM/" 2>/dev/null || true
    cp -a "$mnt"/image/qdsp6m.qdb "$FW_QCOM/" 2>/dev/null || true
}

copy_bluetooth() {
    local mnt="$1"
    echo "==> Extracting WCN7860 Bluetooth firmware from bluetooth${SLOT}..."
    cp -a "$mnt"/image/gngbtfw20* /usr/lib/firmware/qca/ 2>/dev/null || true
    cp -a "$mnt"/image/gngbtnv20* /usr/lib/firmware/qca/ 2>/dev/null || true
}

mount_ro_copy modem copy_modem_a || echo "WARNING: modem${SLOT} not found" >&2
mount_ro_copy modemfirmware copy_modemfirmware || echo "WARNING: modemfirmware${SLOT} not found" >&2
mount_ro_copy bluetooth copy_bluetooth || echo "WARNING: bluetooth${SLOT} not found" >&2

echo "==> Firmware check:"
ls -la "$FW_QCOM/modem.mdt" "$FW_QCOM/ipa_fws.mdt" "$FW_QCOM/adsp.mdt" "$FW_QCOM/cdsp.mdt" /usr/lib/firmware/qca/gngbtfw20.mbn 2>&1 || true
echo "==> Done."
