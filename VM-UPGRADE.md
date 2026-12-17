# VM upgrades and rollback

Complete any pending disk reduction or restoration and verify Windows before changing agent versions. An older agent may automatically expand a prepared partition.

Use matching host and guest components built from this fork. Follow **How to upgrade an existing VM** in the [0.1.18 instructions](https://github.com/jamesstringer90/appsandbox/blob/bb5187a64f088f86234744497ef3b40ed8185cc5/README.md) with the corresponding fork package. Save your work before running the guest upgrader. It restarts the VM automatically.

Before rollback, record each VM's `Id` and `DisplaySize` entries from `vms.cfg`. Preserve both `vms.cfg` and `vms.cfg.displays`. A legacy host can discard the size entries when saving the VM list. After upgrading again, check each display in the editor before starting Windows. Reenter missing resolutions by VM ID and display number.

Use matching host and guest packages for automation. If the helper closes an input connection because the host cannot interpret a withheld input result, check the guest before retrying a batch.
