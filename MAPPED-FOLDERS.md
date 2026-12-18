# Persistent host folders for Windows guests

This proposal targets Windows guests on Windows hosts. A guest process should be able to build or render directly into an approved host folder without another virtual disk, guest disk expansion or a synchronized copy.

## Mapping contract

The VM editor and API should store the host directory, guest directory or drive letter and access mode against the persistent VM ID. Default to read-only. Show the actual connection state and any error for each mapping. An unavailable directory must never redirect writes to another location. Restore mappings after guest and host restarts in the identity and session that runs the workload.

The host controls the allowed roots and enforces write permissions. Reject escaping paths, links to outside objects, conflicting destinations and access across VMs. Test revocation with open handles. Report a pending removal until access ends. Never silently broaden permissions or firewall rules.

## Transport decision

First test Windows Sandbox style mapping using the [HCS VirtualSmb device](https://learn.microsoft.com/en-us/virtualization/api/hcs/schemareference#virtualsmb) and guest path projection. The existing GPU provisioning client copies files over Plan 9. Preserve those shares and the GPU startup sequence.

Require a write from the actual installed Windows guest that the host can read, followed by a host edit visible in the guest. A successful HCS start alone does not prove filesystem support. Compare other transports only if they meet the same isolation requirements. Prefer a faster alternative only with measured benefits and reliable recovery. Document each guest change as a separate command for owner approval before applying it.

## Acceptance tests

- Create, read, rename and delete files from the guest and verify the host results. Deny writes on read-only mappings. Deny access outside the selected roots, including through junctions and other VMs.
- Exercise add, edit, removal, absent host storage, conflicting letters, guest reboot and host reboot. Check access from the actual development agent.
- Check notifications in both directions, long paths and conflicting locks. Measure large sequential reads and writes, a many-file workload, and clean and incremental C++ builds against local guest and host baselines. Report file counts, sizes, elapsed times and throughput.
- Verify that guest disk usage does not grow by the output size. Check GPU acceleration and rendering before and after mapping, including after reboot.
- Record the chosen transport, limitations, measured results, guest commands and rollback steps before requesting merge.
