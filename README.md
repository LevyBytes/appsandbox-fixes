# appsandbox-fixes

A fork of [App Sandbox](https://github.com/jamesstringer90/appsandbox) by James Stringer. For what App Sandbox is, its features, requirements, setup and tips, see the [upstream README](https://github.com/jamesstringer90/appsandbox#readme).

## Differences from upstream

### Mouse capture

- A VM window takes mouse input only after a click on its picture, and that click is delivered to the VM. A click on the black bars around a letterboxed picture does nothing.
- While engaged, the pointer is held inside the VM's picture until Alt+Tab, including while the guest shows its cursor. The window title adds "Alt+Tab releases the mouse".
- While engaged, every key goes to the VM, including the Windows key and the viewer's hotkeys. Alt+Tab goes to the host and releases the pointer, even while Tab is held down in the VM.
- Movement pushed outward at the picture's edge reaches the guest as relative movement, for games that read the mouse directly.
- Losing activation or the agent taking control also releases the pointer. Going back in takes another click.

### Multiple displays

- A Windows VM supports up to 16 displays. In the VM list, click **+** under **Displays** and enter the width and height before the monitor connects. Click the display count to edit a resolution, even while the VM runs. The row menu also has **Add Display** and **Edit Displays**.
- Display 1 defaults to 1920x1080. For a portrait second screen, enter 1080x1920. Each virtual monitor advertises one resolution at 60 Hz. Applying a change reconnects that monitor and may briefly blank its window. Resizing a host window leaves the guest resolution alone.
- The guest display helper uses separate desktop sources by default. Keep automatic display management enabled for this behavior. The minus button removes the highest numbered display.
- The clicked viewer keeps mouse capture even if a game moves the guest cursor onto another display. To switch, press Alt+Tab and click inside the other viewer. Opening or reconnecting an extra display leaves the active window alone.
- When a click starts capture, the guest input helper releases a cursor restriction confined entirely outside the selected display. A game can impose another restriction later. If the helper cannot return the cursor, it withholds presses on the wrong display.
- Each display has its own agent overlay. Audio and clipboard are shared across the VM's windows.
- Closing an extra display's window unplugs that monitor. Closing display 1 unplugs every extra display.
- The VM stores each resolution in `vms.cfg` as `DisplaySize2=1080x1920`, for example. Older `DisplayCount` entries have no sizes, so add those extra displays again. Window positions and maximized state remain in `display_windows.json`.
- The host also saves connector sizes by VM ID in `vms.cfg.displays`. Keep this file beside `vms.cfg` during rollback. An older host ignores the sizes. When you return to this version it restores sizes for VMs whose entries lost them.
- Use matching builds of the host, the guest display driver (`tools/vdd`), the guest display helper and the input helper. The new driver waits for a primary resolution from the host. Older hosts cannot supply it.

### Hardware identity, protection and isolation

- Each VM has a fixed hardware UUID and serial number, generated once and never the host's own. Each VM also has maker, model, family, version and SKU names, copied from the host. All seven can be set at creation or edited later, in the window and through the API.
- `Protected=1` in a VM's record in `vms.cfg` refuses deletion and any change to its hardware identity or guest state isolation.
- A Windows guest can be started without guest state isolation, so the names reach the guest. Such a VM has no TPM. VMs are always created with isolation.

### Automation API

- An automation click whose pointer the guest could not place, or whose press it held back, stops the batch with `409 input_withheld` and the index of the stopping action (`handledActions`). This also applies on the macOS host. The host attempts to release held keys and buttons, and retries unsent releases before further input.
- Deleting a protected VM, or changing its identity, is refused with `403 vm_protected`. A hardware UUID another VM already has is refused with `409 hardware_uuid_in_use`.
- See the [API documentation](tools/headless-api/README.md) for the fields and responses.

### Security and reliability

- The new display channels accept connections only from SYSTEM and Administrators on the host. In a Windows guest, every listener of the shared transport accepts connections from the VM's host only.
- Saves of `vms.cfg` are serialized, so a failed save can no longer be written by another save. A viewer setting change writes only that setting to `display_settings.json`.

## License

App Sandbox is licensed under the [MIT License](LICENSE), Copyright (c) 2026 James Stringer. Guest drivers and bundled third-party components keep their own licenses; see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
