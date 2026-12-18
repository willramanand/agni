# Hot Reload Example (`std::dylib::reload`)

Demonstrates live dev-only code hot-reloading using `--lib reloadable` (`[lib] kind = "reloadable"`),
`std::dylib::Reloadable<Api>`, `reflect::layout_id<T>()`, and `ReloadSafe` state validation.

## Running

```powershell
agnic build guest.agni --lib reloadable --debug=full -o guest.dll
agnic build host.agni -o host.exe
.\host.exe guest.dll
```

Rebuild `guest.agni` while `host.exe` is running; `Reloadable.poll()` picks up `<output>.reload`,
copies the DLL into this host's own owner-only `.agni/hot/<pid>-<nonce>/` (so Windows never locks the
build output and no other running host's image is overwritten), binds host allocator / stdout /
panic tables, checks `ReloadInfo` API & state layouts, and swaps live.

New hosts stage libraries under `.agni/hot`. Hosts built with the earlier standard library use `.crux/hot`.
Each host prunes ended sessions only in its own staging tree. Leave earlier sessions in place until their hosts exit.
