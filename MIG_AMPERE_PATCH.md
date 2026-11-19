# MIG AMPERE Patch

This document describes an optional, NVIDIA Ampere-specific patch available on this branch.
This is required to use the mig-broker-mod plugin, which enables dynamic MIG repartitioning, on NVIDIA Ampere GPUs.
 
---

## Support for closing device file descriptors after retrieving HW topology via hwloc 

* **Patch file:** src/mig-ampere.patch
* **Target hardware:** NVIDIA Ampere GPUs
* **Default state:** Not applied
* **Purpose:** NVIDIA Ampere GPUs require to kill all processes that are running on the device [1], 
which include those keep opening any of the device FDs (/dev/nvidia\*). Once hwloc opens these files, 
it does not always close them even if the hwloc handler is closed. The patch avoids this situation by 
simply calling hwloc in a child process and killing it after retrieving the topology. 

## When to Apply vs. Skip
* **Apply this patch** if you use the mig-broker-mod plugin on Ampere GPUs.
* **Skip this patch** if you use the mig-broker-mod plugin on Hopper or later GPUs.

## How to Apply
Run the following from the repository root **before** running `./configure` and `make`:

```bash
git apply --check src/mig-ampere.patch && git apply src/mig-ampere.patch
```

## Reference
[1] https://docs.nvidia.com/datacenter/tesla/mig-user-guide/latest/getting-started-with-mig.html
