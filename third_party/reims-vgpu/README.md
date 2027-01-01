# reims-vgpu

Metal for the guest, carried out with Vulkan on the host. From https://github.com/steelbrain/reims-vgpu
at revision `e343e4c18365b9e0fcd17b6f6b4bdc8f9fa9fbf1`, GPL-2.0-or-later OR LGPL-3.0-or-later (see `LICENSE`).

The sources are not in this repository: `scripts/fetch-deps.ps1` fetches that revision into
`_deps/src/reims-vgpu`, applies the patches and checks that the result is the expected one.
`reims-vgpu.patch` holds

- the changes that iDroid (https://github.com/tiann/iDroid, `gpu/patches/reims-vgpu` at
  `648bf35baa699f8a814e8c61c16670a692cc7757`) makes, with its preparation for Android done, and
- the changes for Windows on top: the window of the host program (`native/hwnd.rs`), memory shared with the
  guest's processes, ASTC textures decoded where the graphics card has none (`rt_platform/astc.rs`), and an
  allocator that waits when Windows has no memory for the moment (`reims-vgpu-c/src/patient.rs`).

`rotation.patch` draws the screen on its side in the window.

To change it, work in `_deps/src/reims-vgpu`, write the difference to the sources as they were into a patch of its own
with `git diff --binary --full-index`, and put its name and the new tree (`git write-tree`) into `scripts/fetch-deps.ps1`.