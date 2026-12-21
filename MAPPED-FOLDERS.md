# Mapped folders for Windows guests

A Windows VM can use folders on the host directly, so builds and renders write to host storage instead of the guest disk. Each mapping joins a host folder to a folder path in the guest, read-only or read-write.

## Setting up a mapping

Mappings are edited in the VM's Edit window under **Mapped folders**, or through the API with `mappedFolders` in a VM edit request. They change only while the VM is stopped and take effect at its next start. A VM holds up to 16 mappings. New mappings are read-only until Read-only is cleared.

App Sandbox checks each mapping when it is saved:

- The host folder must exist on a local fixed drive. It cannot be a drive root, a link or a folder reached through a link, and it cannot contain or sit inside App Sandbox's data folder, its program folder or any VM's folder.
- The guest folder must be a full path such as `C:\Shared`. It cannot be in `Windows`, `Program Files`, `Program Files (x86)`, `ProgramData`, `Recovery`, `System Volume Information`, `Boot`, `EFI` or a top-level folder whose name starts with `$`, and it cannot be the `Users` folder itself.
- No two mappings of a VM can overlap on the host or in the guest.

A new VM's disk location cannot be inside the host folder of any mapping.

Two conditions are checked in the guest each time the VM starts, so a saved mapping can still fail then: the guest folder's parent folder must exist, and the guest folder, if it exists, must be empty.

A mapping names a path, not a particular folder: whatever real folder is at that path when the VM starts is mapped, so a folder can be replaced without editing the mapping.

The mappings are stored per VM in `%ProgramData%\AppSandbox\vms.cfg.mappings`.

App Sandbox starts the guest setup over SSH once per start, so the VM needs SSH with the App Sandbox key. The folder contents travel over the virtual SMB device on VMBus, not over SSH. Each folder appears at its guest path once the VM has started and the key is deployed. While the VM runs, each mapping shows its state in the VM list: connecting, connected or failed with the reason.

## How a folder is connected

When a VM with mappings starts, App Sandbox adds the HCS `VirtualSmb` device. This is the virtual SMB device Windows Sandbox uses. Once the guest's SSH key is deployed, App Sandbox:

1. grants the VM access to each host folder, revoked again when the VM stops;
2. adds an empty read-only share `k` (`ReadOnly`, `ShareRead`, `NoOplocks`) from the VM's `vsmb-empty` folder;
3. adds one share per mapping: read-only shares use `ReadOnly`, `ShareRead`, `CacheIo` and `PseudoOplocks`, and read-write shares use the default options.

In the guest, a PowerShell script runs once as SYSTEM through a one-time scheduled task. It removes the task and its own file after starting. It:

1. starts the SMB redirector's vSMB instance;
2. binds the instance to the VM's VMBus transport;
3. holds a handle on the empty share `k` to keep the connection open;
4. joins each share to its guest folder with the Windows Bind Filter, read-only where the mapping is read-only.

Each share is checked again once added: if the VM has stopped, or the host path no longer names the folder that was checked, the share is removed before the guest can use it. When a mapping fails in the guest, its share stays attached to the VM until it stops. hcsshim also leaves direct-mapped shares in place, because removing one can break handles still open on it.

Nothing is installed in the guest. The guest steps follow Microsoft's [hcsshim gcs-sidecar](https://github.com/microsoft/hcsshim/blob/main/internal/gcs-sidecar/vsmb.go), which keeps its handle on the empty `defaultEmptyShare` that [hcsshim](https://github.com/microsoft/hcsshim/blob/main/internal/uvm/create_wcow.go) adds with the same options. The folder binding follows [go-winio's bind filter](https://github.com/microsoft/go-winio/blob/main/pkg/bindfilter/bind_filter.go).

## Behavior in the guest

- A mapping applies to the whole VM: every guest account, including accounts without administrator rights, can read it, and can write to it when it is read-write.
- The host enforces read-only mappings. The guest cannot create, change, rename or delete files in them.
- Links on the host inside a mapped folder are not followed from the guest. The guest cannot create links in a mapped folder.
- When Windows in the VM restarts, App Sandbox stops the VM. The next start connects the mappings again.
- GPU-PV and its driver shares work alongside mapped folders.
