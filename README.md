# Files

Files — the FreeBSD-X file manager.

Shows your home folder, `/tmp`, its ZFS snapshots and the drives mounted in
`/media`.

- A click opens. Right-click (or `⋯`) for Copy, Cut, Rename and Move to Trash;
  Ctrl+click, Shift+click or "Select" for several.
- Keys: arrows, Enter, Space, Ctrl+A, Ctrl+C / X / V, F2 rename, Delete (to the
  Trash), Ctrl+Shift+N new folder, Backspace up, F5 again, Esc.
- Nothing is overwritten: what's replaced goes to the Trash, and only "Empty
  Trash" deletes.

The app is sandboxed: the desktop does the work, through `com.freebsdx.Files`
(`include/shared/protocol/files.h`), for this app only.

Part of **FreeBSD-X**, a GUI platform for FreeBSD. The full workspace is a
multi-repo project assembled with the [`repo`](https://gerrit.googlesource.com/git-repo)
tool:

```sh
repo init -u https://github.com/freebsd-x/manifest.git
repo sync
```

## License

Released under the MIT License — see [LICENSE](LICENSE).
