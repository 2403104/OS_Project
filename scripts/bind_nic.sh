#!/bin/bash

echo "--------------------------------------------------------"
echo "Binding [NIC] with [vfio-pci] (no-IOMMU mode)."

# IOMMU is disabled on this machine, so vfio must run in unsafe no-IOMMU mode.
sudo modprobe vfio enable_unsafe_noiommu_mode=1
sudo modprobe vfio-pci

# Uses the DPDK 25.11 tools in /usr/local. Linux loses the NIC (wired network) until unbind.
if ! sudo /usr/local/bin/dpdk-devbind.py --bind=vfio-pci --noiommu-mode 0000:04:00.0; then
  echo "Binding FAILED."
  exit 1
fi

echo "--- Status Check ---"

sudo /usr/local/bin/dpdk-devbind.py --status-dev net | grep 04:00.0

echo "Binding Done."
echo "--------------------------------------------------------"
