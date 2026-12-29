# Files

Files — the FreeBSD-X file manager.

Shows your home folder, `/tmp`, its ZFS snapshots and the drives mounted in
`/media`.

- Places at the left: Home, the usual folders, Trash, Snapshots, drives. Files can
  be dropped on them: they move there (to another drive, they're copied).
- The path at the top can be typed in: Ctrl+L (or just "/"), then Enter. "~" is your home folder,
  and a file's path opens its folder. The arrows beside it, and Alt+Left and Alt+Right, go back
  and forward, as in a browser; Alt+Up goes one folder up.
- Click a heading to sort by it, again for the other way round. Type to see only
  the names that have it (Esc ends that). Ctrl+H or "Hidden files" shows the names
  that start with a dot. The sorting and that switch are remembered.
- Ctrl+Z or "Undo" takes back the last rename, new folder, copy, move or move to
  the Trash. A copy goes to the Trash; what has changed since stays as it is.
- A click opens. Right-click (or `⋯`) for Copy, Cut, Rename and Move to Trash;
  Ctrl+click, Shift+click or "Select" for several.
- Keys: arrows, Enter, Space, Ctrl+A, Ctrl+C / X / V / Z, Ctrl+F filter, F2 rename, Delete (to the
  Trash), Ctrl+Shift+N new folder, Backspace up, F5 again, Esc.
- "Shared folder…" opens folders that other computers share: [how](docs/shared-folders.md)
  ([한국어](docs/shared-folders.ko.md)).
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
