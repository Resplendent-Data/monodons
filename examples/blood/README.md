# Embed Monodons in Blood

This application uses Monodons directly. It needs Blood 0.0.26 and a native C toolchain. It runs without Python, a database server or a separate Monodons library.

From the repository root:

```sh
blood pkg fetch
mkdir -p build
blood build monodons_demo.main -o build/monodons-demo
./build/monodons-demo
```

Expected output: `0`, `1`, `2`, one number per line.

## Use it in your workspace

1. Put the Monodons source and your app under one workspace root. List both package directories in `workspace.blood`, as in [this workspace](../../workspace.blood). Pin the toolchain at the workspace root.
2. Copy the `Dep` in [package.blood](package.blood) into your app. Adjust `path` relative to the app's package directory. Run `blood pkg lock` at the workspace root. `allow_ffi: true` permits the engine's native C services; review them before granting access. Blood capabilities do not sandbox C.
3. Adapt [src/main.blood](src/main.blood). Provide `monodons.Web`, `monodons.Mem` and `std.tasks.PoolTasks` in `main`; other functions that use the database list `monodons.Web`, `monodons.Mem` and `std.tasks.Tasks` in `needs`. Use `Conn.start("", settings)` for an in-memory database. For a persistent database, pass a path and check errors on close.

`run` starts a statement. Bind its values as pairs of a position or name and a value, such as `("1", monodons.e_int(n))` for the first `?`. Use `e_const_f` for floats, `e_str`, `e_bool` and `e_null` for the others. `next` can still fail as it produces chunks. Drain it to `.None` for the complete result. The example reads a known `BIGINT`: check `is_ok(row)` for NULL, then use `at(row)` to handle constant columns. Use `col.text(row)` for a known non-null `VARCHAR`. Other types have different physical layouts, described in [col.blood](../../src/col.blood).

Propagate `monodons.Err` or handle `kind` and `msg`. The example closes the connection on an earlier error and propagates a failure of the normal close. Use trusted SQL and inputs. This native API is still provisional.
