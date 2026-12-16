# Testing a Luau Mod Offline (`vise-manage test`)

`vise-manage test` runs a mod's tests without the game on both **Windows** and **Linux**. Each test file gets a fresh copy of the mod's scripts, loaded by the real Luau plugin, with a **fake game** behind every native: natives answer with zeros (`false`, `0`, an empty handle) unless a test says otherwise, and every call the mod makes is recorded so a test can check it.

```text
my_mod/
  my_mod.luau           -- the mod's scripts, as they go in the game's scripts folder
  lib/                  -- its own modules, if any
  tests/
    warp.test.luau      -- tests: any file named <name>.test.luau
```

```bash
python3 path/to/VISE/scripts/vise-manage.py test ./my_mod
```

```text
PASS tests/warp.test.luau > warps the player to the garage
FAIL tests/warp.test.luau > keeps the car
     tests/warp.test.luau:21: expected 1, got 0

1 passed, 1 failed (1 file)
```

The exit code is 0 when every test passed, 1 when one failed, and 2 when the run could not start (no tests, no runner).

## Writing tests

A mod made with `vise-manage new-mod <name> --lang luau` starts with `tests/<name>.test.luau`, two passing tests to build on.

```luau
local T = require("vise_test")

T.fake("PLAYER::PLAYER_PED_ID", "h", 1)
T.fake("ENTITY::GET_ENTITY_COORDS", "v3", 100, 200, 30)

T.test("warps the player to the garage", function()
    vise.events.emit("garage:warp")          -- poke the mod the way the game or a menu would
    local calls = T.calls("ENTITY::SET_ENTITY_COORDS", "h,v3,b,b,b,b")
    T.equal(#calls, 1)
    T.equal(calls[1][1], 1)                  -- the handle faked above
    T.near(calls[1][2].x, -42.5)
    T.logged("warped")
end)

T.test("reports the position every second", function()
    T.fake("ENTITY::DOES_ENTITY_EXIST", "b", true)
    T.wait(1500)                             -- game time passes; the mod keeps ticking
    T.logged("player at 100.0 200.0 30.0")
end)
```

| Function | What it does |
| :--- | :--- |
| `T.test(name, fn)` | Adds a test. Tests run in order, starting on the first tick, once every script of the mod has loaded. A name used twice in a file is reported as `name (2)`. A test that raises something other than a message (`error({ code = 7 })`) fails with what it raised: `raised {code = 7}`. |
| `T.fake(native, types, ...)` | Makes a native answer with these values from now on. `types` are its return types as in a signature after `->`: `i32`, `u32`, `i64`, `u64`, `f32`, `b`, `h` (a handle, given as a number), `v3` (three numbers or one `{ x, y, z }`), or several (`"b,f32"`). |
| `T.fake_seq(native, types, results)` | Returns successive scripted values on each call to `native`, clamping to the last entry once exhausted. Useful for multi-tick polling loops such as `STREAMING::HAS_MODEL_LOADED` (`{ false, false, true }`). Each entry is a single value (for single-value `types`) or a table of values (for multi-value `types` or `v3`). |
| `T.fake_out_buf(native, arg_index, kind, ...)` | Writes bytes into a caller-provided `buf` argument (`arg_index` is 0-based) whenever `native` is invoked. `kind` is one of `f32`, `i32`, `u32`, `i64`, `u64`, `b`, `h`, `v3`, or `bytes` (raw byte string). |
| `T.unfake(native)` / `T.reset()` | Back to zeros for one native (clearing its return fake, sequence, and out-buffer writes) / forget every fake, out-buffer write, recorded call, event, and held input. |
| `T.call_count(native)` / `T.assert_called(native, count?)` / `T.assert_not_called(native)` | Counts or asserts how many times `native` was called since the last reset. |
| `T.calls(native, signature?)` | The mod's calls to a native since the last reset (the last 64), each a list of its arguments read with the signature's argument types: numbers, booleans, a handle as its number, `v3` as `{ x, y, z }`, `str` (bounded UTF-8 string snapshotted at call time), and `buf` / `buf:N` (bounded raw byte string snapshotted at call time). |
| `T.events(name?)` / `T.clear_events()` | Lists events emitted on `vise.events` since the last clear (`{ { name = ..., payload = ... }, ... }`), optionally filtered by exact `name`. Internal `vise_test:*` events are excluded. |
| `T.reload(script_name?)` | Triggers a real Luau hot-reload cycle for one script (by filename/stem) or all mod scripts in the test workspace, allowing tests to verify `vise.hot` state preservation and `vise.on_unload` cleanup. |
| `T.storage_seed(script_stem, table)` / `T.storage_read(script_stem)` | Seeds or reads a mod script's `vise.storage` JSON file directly in the test workspace. `storage_read` returns `(table, true)` when the file exists, or `(nil, false)` when absent. |
| `T.logged(text)` / `T.log_count(text)` | Whether / how often the scripts' `vise.log` lines contained `text` (plain text). |
| `T.wait(ms)` | Lets game time pass. |
| `T.press(key)`, `T.hold(key)`, `T.release(key)` | Keyboard keys, by the names `vise.input` takes (`"F9"`, `"E"`, `"SHIFT"`). `T.press` holds a key for one tick, so the mod's `vise.input.just_pressed` is true once; `T.hold` keeps it down until `T.release`. Only keys the tests press are down (the real keyboard is not read), and `T.reset()` lets them all go. An unknown name is an error. |
| `T.pad_press(name)`, `T.pad_hold(name)`, `T.pad_release(name)`, `T.pad_axis(name, value)` | A controller, by the names `vise.input` takes: buttons (`"A"`, `"CROSS"`, `"DPAD_UP"`, `"R2"`) and axes (`"LX"`, `"LY"`, `"RX"`, `"RY"` from -1 to 1, `"LT"`, `"RT"` from 0 to 1). `T.pad_press` holds a button for one tick (`vise.input.pad_just_pressed` is true once); an axis stays where it is set. The pad is unplugged (`pad_connected()` is false) until a test uses it, it reports type `generic`, and `T.reset()` unplugs it again. Real controllers are not read. An unknown name or an out-of-range value is an error. |
| `T.expect(v)` | Chainable matcher builder: `:to_equal(expected)`, `:to_contain(item_or_substr)`, `:to_match(pattern)`, `:to_be_truthy()`, `:to_be_falsy()`, `:to_be_near(expected, tol?)`, `:to_throw(pattern?)`. |
| `T.equal(a, b)`, `T.near(a, b, tolerance?)`, `T.truthy(v)`, `T.fail(message)` | Checks. A failed check stops that test and names the line. `T.equal` compares tables by what they hold (nested tables and cycles included) and shows them in the failure; `T.near` fails on NaN. |
| `T.handle(n)` | A handle as natives return it, to compare with one a script stored. |

What to know:

- A test passes unless it raises an error. A script error in the mod while the tests run (a `Luau ... failed` line) fails the file, with the error and its line.
- The tests of one file share one game: the mod keeps its state from test to test. Put tests that need a fresh mod in their own file.
- Natives that write into a buffer leave the buffer untouched unless configured with `T.fake_out_buf`.
- Unknown native names in `T.fake`, `T.fake_seq`, `T.fake_out_buf`, `T.calls`, and `T.unfake` are errors, so a typo shows up at once.
- VISE's own natives (`VISE::_SET_TEXT_LABEL`, `VISE::_CREATE_PED`, `VISE::_ADD_CASH` and the rest) are in the fake game too, answering zeros until faked, so a mod that uses them can be tested.
- A file that does not finish within 120 seconds of game time fails; raise it with `--seconds`.
- `vise.storage` writes go into the temporary copy, so every file starts with empty storage unless seeded via `T.storage_seed`.

## Options

| Option | Use |
| :--- | :--- |
| `--tests <folder>` | Where the `*.test.luau` files are (default `<mod>/tests`). |
| `--filter <text>` | Only report tests whose name contains the text (case-insensitive). |
| `--bail` | Stop after the first failing test file. |
| `--list` | List discovered `<name>.test.luau` files without executing them. |
| `--seconds <n>` | Game seconds a file may run, 0.001 to 3600 (default 120). |
| `--verbose` | Also print the scripts' `vise.log` lines. |
| `--keep` | Keep each file's temporary copy of the mod, to look at what it wrote. |
| `--json <path\|->` | Write a machine-readable JSON report (`vise.mod_test_report.v1`) to `<path>`, or to stdout when `-` is given. |
| `--junit <path>` | Write a JUnit XML report with per-test durations and failure details to `<path>` for CI test-summary integrations. |
| `--watch` | (`vise-manage test` only) Watch `.luau` files in the mod and test folders and re-run tests automatically on changes. |
| `--runner <path>` | The `vise-mod-test` program to use. By default `vise-manage` checks a bundle's `bin/`, `PATH`, or the newest build in a VISE build folder (`build/`, `build-linux/`, or one level down such as `build/luau-x64/`). |

`vise-mod-test` is built with the Luau plugin (`-DVISE_BUILD_LUAU_PLUGIN=ON`) on both Windows and Linux and ships in the offline Luau package's `bin/`, next to `scripts/lib` and the natives map it uses. It can also be run directly: `vise-mod-test <mod folder> [options]`.

## A GitHub check for your mod

Copy [`sdk/github/mod-tests.yml`](../sdk/github/mod-tests.yml) to `.github/workflows/mod-tests.yml` in the mod's repository. On every push and pull request it builds `vise-mod-test` from VISE (cached between runs), runs the tests on `ubuntu-latest` (or `windows-latest`), and marks failures on the test lines:

```yaml
jobs:
  test:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - uses: letilav0/VISE/.github/actions/mod-test@main
        with:
          path: .            # the folder with the mod's .luau scripts
          # tests: tests     # optional, default <path>/tests
          # filter: warp     # optional
          # junit: reports/mod-tests.xml   # optional JUnit XML output
          # json: reports/mod-tests.json   # optional JSON output
```

Pin `@main` to a release tag or commit to keep the fake game the same from run to run.
