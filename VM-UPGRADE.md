# VM upgrades and rollback

Complete any pending disk reduction or restoration and verify Windows before changing agent versions. An older agent may automatically expand a prepared partition.

Use matching host and guest components built from this fork. Follow **How to upgrade an existing VM** in the [0.1.18 instructions](https://github.com/jamesstringer90/appsandbox/blob/bb5187a64f088f86234744497ef3b40ed8185cc5/README.md) with the corresponding fork package. Save your work before running the guest upgrader. It restarts the VM automatically.

Before rollback, record each VM's `Id` and `DisplaySize` entries from `vms.cfg`. Preserve both `vms.cfg` and `vms.cfg.displays`. A legacy host can discard the size entries when saving the VM list. After upgrading again, check each display in the editor before starting Windows. Reenter missing resolutions by VM ID and display number.

Use matching host and guest packages for automation. If the helper closes an input connection because the host cannot interpret a withheld input result, check the guest before retrying a batch.

## Windows gamepad recovery

If an abandoned controller cannot unplug or release its controls, desktop input waits for confirmation. After five seconds of persistent retries, the next connection probe requests one restart of the guest's virtual gamepad bus. A temporary loss of the driver does not confirm release.

If input remains unavailable, use an existing administrative SSH connection to the Windows 11 guest. Run `pnputil /restart-device /deviceid "Root\AppSandboxPad"` inside the guest to restart the virtual gamepad devices. This disconnects all virtual controllers on that bus. If Windows cannot restart them or SSH is unavailable, save work where possible and use the host app's graceful VM shutdown, then start the VM again.

If the upgrader skips the optional gamepad files, check the upgrade log before retrying. When restoration fails, keep the backup at the logged path. The agent upgrade can succeed while gamepad support remains unavailable.
