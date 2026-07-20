#!/usr/bin/env bash

# Push only the newly built application image to one or more tester boards.
# The script deliberately does not flash bootloader, partition table, or NVS.
# It verifies each deployment by waiting for /health to report app/version.txt.

# -u catches unset variables; pipefail preserves failures inside future pipelines.
set -uo pipefail

# Resolve paths relative to this script so it works from any current directory.
readonly SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
readonly REPOSITORY_DIR="$(cd -- "${SCRIPT_DIR}/.." && pwd)"
readonly APP_DIR="${REPOSITORY_DIR}/app"
readonly FIRMWARE_BIN="${FIRMWARE_BIN:-${APP_DIR}/build/app.bin}"
readonly OTA_PORT="${OTA_PORT:-8080}"
readonly EXPECTED_VERSION="$(tr -d '[:space:]' < "${APP_DIR}/version.txt")"
readonly HEALTH_ATTEMPTS=30

usage()
{
    echo "Usage: $0 BOARD_IP [BOARD_IP ...]" >&2
    echo "Run this script inside the ESP-IDF devcontainer after: idf.py build" >&2
}

# A target is mandatory because broadcast/subnet-wide OTA would be unsafe.
if (( $# == 0 )); then
    usage
    exit 2
fi

# curl supplies bounded connect/upload requests and useful HTTP failures.
if ! command -v curl >/dev/null 2>&1; then
    echo "curl is required but was not found" >&2
    exit 1
fi

# Refuse to upload if the caller has not produced the expected build artifact.
if [[ ! -f "${FIRMWARE_BIN}" ]]; then
    echo "Firmware image not found: ${FIRMWARE_BIN}" >&2
    echo "Build it from ${APP_DIR} with: idf.py build" >&2
    exit 1
fi

failures=0

# Boards are handled independently so one unreachable target does not hide others.
for board_ip in "$@"; do
    base_url="http://${board_ip}:${OTA_PORT}"

    # Preflight confirms this address actually exposes the expected OTA service.
    echo "[${board_ip}] Checking ${base_url}/health"
    if ! current_health="$(curl --fail --show-error --silent --connect-timeout 3 --max-time 5 "${base_url}/health")"; then
        echo "[${board_ip}] Board is not reachable on OTA port ${OTA_PORT}" >&2
        failures=$((failures + 1))
        continue
    fi
    echo "[${board_ip}] Current: ${current_health}"

    # The raw request body is exactly app.bin; firmware writes it to inactive slot.
    echo "[${board_ip}] Uploading ${FIRMWARE_BIN} as version ${EXPECTED_VERSION}"
    if ! curl --fail-with-body --show-error --silent --max-time 60 \
        --header "Content-Type: application/octet-stream" \
        --data-binary "@${FIRMWARE_BIN}" \
        "${base_url}/ota"; then
        echo "[${board_ip}] OTA upload failed" >&2
        failures=$((failures + 1))
        continue
    fi

    # Reboot briefly removes HTTP; retry until the new image reports its version.
    verified=false
    for ((attempt = 1; attempt <= HEALTH_ATTEMPTS; attempt++)); do
        if updated_health="$(curl --fail --silent --connect-timeout 2 --max-time 3 "${base_url}/health" 2>/dev/null)"; then
            if [[ "${updated_health}" == *"\"version\":\"${EXPECTED_VERSION}\""* ]]; then
                echo "[${board_ip}] Verified: ${updated_health}"
                verified=true
                break
            fi
        fi
        sleep 1
    done

    if [[ "${verified}" != true ]]; then
        echo "[${board_ip}] Board did not return expected version ${EXPECTED_VERSION}" >&2
        failures=$((failures + 1))
    fi
done

if (( failures > 0 )); then
    echo "OTA deployment finished with ${failures} failure(s)" >&2
    exit 1
fi

echo "OTA deployment completed successfully"
