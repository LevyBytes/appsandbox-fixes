# appsandbox-fixes

A fork of [App Sandbox](https://github.com/jamesstringer90/appsandbox) by James Stringer. For what App Sandbox is, its features, requirements, setup and tips, see the [upstream README](https://github.com/jamesstringer90/appsandbox#readme).

This fork includes all of upstream `main` up to [`67c4b60`](https://github.com/jamesstringer90/appsandbox/commit/67c4b60a80c760071ded1b54b50cb6b024905016). The differences are listed below. They are on the Windows host unless noted. This fork publishes no releases.

## Differences from upstream

### Mouse capture

- A VM window takes mouse input only after a click on its picture, and that click is delivered to the VM. A click on the black bars around a letterboxed picture does nothing.
- While engaged, the pointer is held inside the VM's picture until Alt+Tab, including while the guest shows its cursor. The window title adds "Alt+Tab releases the mouse".
- While engaged, every key goes to the VM, including the Windows key and the viewer's hotkeys. Alt+Tab goes to the host and releases the pointer, even while Tab is held down in the VM.
- Movement pushed outward at the picture's edge reaches the guest as relative movement, for games that read the mouse directly.
- Losing activation or the agent taking control also releases the pointer. Going back in takes another click.

### Multiple displays

- A Windows VM can have up to 16 displays, each in its own window. A Displays column in the VM list has remove and add buttons, and the row's context menu offers the same.
- On a running VM, Add plugs a monitor into the guest and opens its window, and Remove unplugs the highest-numbered display. On a stopped VM, the buttons set how many displays it starts with.
- The pointer moves between a VM's windows as between monitors, following the guest's own display layout, and stays inside the VM until Alt+Tab. The window the pointer enters comes to the front.
- A new display takes display 1's resolution, refresh rate, window size and Match window size setting. Every display's window has display 1's options and its own agent overlay. Audio and clipboard are shared across the VM's windows.
- Closing an extra display's window unplugs that monitor. Closing display 1 unplugs every extra display.
- The count is kept in `vms.cfg` as `DisplayCount=`. Each window's position and maximized state are kept in `display_windows.json` in the VM's folder.
- Multiple displays need this fork's guest display driver (`tools/vdd`) and input helper (`tools/agent/appsandbox-input.c`) inside the VM. With older guest components, display 1 works as before and Add is disabled.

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
