# Hot Reload Example (`std::dylib::reload`)

Demonstrates live dev-only code hot-reloading using `--lib reloadable` (`[lib] kind = "reloadable"`),
`std::dylib::Reloadable<Api>`, `reflect::layout_id<T>()`, and `ReloadSafe` state validation.

## Run the example

Start in `examples/hot_reload`. On Windows, use PowerShell.

```powershell
agni build guest.agni --lib reloadable --debug=full -o guest.dll
agni build host.agni -o host.exe
$guest = (Resolve-Path -LiteralPath .\guest.dll).ProviderPath
.\host.exe $guest
```

On Linux, build and run the shared object in the same directory.

```sh
agni build guest.agni --lib reloadable --debug=full -o guest.so
agni build host.agni -o host
./host "$PWD/guest.so"
```

Pass an absolute path to the guest. The dynamic loader rejects relative paths to staged libraries.

The host prints five steps about 50 ms apart. To try a live edit, increase the loop bound in
`host.agni` from 5 to 1200, rebuild the host and start it again. In a second terminal, change
the step increment in `guest.agni` and repeat the guest build command for your platform.
Look for `reloaded!` followed by the new increment, starting from the previous counter value.

`Reloadable.poll()` picks up `<output>.reload`,
copies the library into this host's own owner-only `.agni/hot/<pid>-<nonce>/` (so Windows never locks the
build output and no other running host's image is overwritten), binds host allocator / stdout /
panic tables, checks `ReloadInfo` API & state layouts, and swaps live.

New hosts stage libraries under `.agni/hot`. Hosts built with the earlier standard library use `.crux/hot`.
Each host prunes ended sessions only in its own staging tree. Leave earlier sessions in place until their hosts exit.
