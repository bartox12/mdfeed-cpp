#!/usr/bin/env bash
# Prints what a benchmark ran on: OS, CPU, memory, compiler. Works on macOS and Linux.
set -u
echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "os: $(uname -srm)"
if [[ $(uname -s) == Darwin ]]; then
  echo "cpu: $(sysctl -n machdep.cpu.brand_string)"
  echo "cores: $(sysctl -n hw.ncpu)"
  echo "memory_gb: $(( $(sysctl -n hw.memsize) / 1024 / 1024 / 1024 ))"
else
  echo "cpu: $(lscpu | awk -F: '/Vendor ID|Model name/ {gsub(/^ +/, "", $2); printf "%s ", $2}')"
  echo "cores: $(nproc)"
  echo "memory_gb: $(awk '/MemTotal/ {printf "%.1f", $2 / 1024 / 1024}' /proc/meminfo)"
  if grep -qi hypervisor /proc/cpuinfo 2>/dev/null || [[ -d /sys/hypervisor ]] || systemd-detect-virt -q 2>/dev/null; then
    echo "virtualized: yes ($(systemd-detect-virt 2>/dev/null || echo unknown))"
  fi
fi
echo "compiler: $(${CXX:-c++} --version | head -1)"
