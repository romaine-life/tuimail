# Testing and updating the running app

tuimail is C. ix/tui draws it, and the `/` palette is ix/fzt. CLAUDE.md has the rules and the
architecture; this file is how to check a change and how the open window is brought up to date.
PowerShell below is development tooling only.

## Build and automated checks

Build and test from the feature worktree as README.md's "Building and testing" says: ix/builder
builds the program and the tests under ASan and UBSan and runs them, each test's output in
`out/test-address/logs/<test>.log`. The C suite also runs LeakSanitizer and ThreadSanitizer on
Linux, clang-tidy and c-checker; run clang-tidy and c-checker too before pushing. Check each
command's exit code, and keep local builds and tests to four cores (`-j 4`: nelsonpc is a gaming
PC). Never install a local build.

Each Rust module's tests were carried over into `test/<module>_test.c`, and each file's first lines
say which, and which weren't. The screen is tested by drawing into a buffer in memory
(`test/ui_test.c`), and the app by `app_test.c`'s, `app_agents_test.c`'s, `app_compose_test.c`'s
and `app_files_test.c`'s app on the tests' made-up mail (`src/demo.c`) with no network: add a
focused test there when what the screen shows changes. The servers are scripted (`test/script.h`)
and the session is a stand-in (`relay_link_test.c`), so nothing reaches the internet.

What a stranger writes is fuzzed by `fuzz/`: libFuzzer's targets for a message, its HTML, a server's
answers and the small pieces (addresses, links, file names), as ix/builder keeps its own (`fuzz` on
Linux). `test/hostile.h` holds one small case for each fault they found: `hostile_test` reads an eighth of each in every build, `hostile_full_test` (nightly) all of it.

`test/live_test.c` runs against GreenMail. The suite's `check-services` job runs it on every pull
request, through tuimail's `service-greenmail` topic, with GreenMail on the job's own network and
its alice and bob accounts set by pipeline-templates' `services.mjs`. nelsonpc has no Docker, so
that's where it runs; elsewhere, without `GREENMAIL_CERT`, it says so and passes. Its header has
the local commands.

The sign-in and accounts tests (`secrets_test.c`) use ix/secrets on a saves folder of the test's
own (`platform_saves_dir_for_test`, `secrets_for_test`), with the PC's chip left alone, so they run
everywhere. The one carry-over from Credential Manager is tested through its reader seam with a stand-in that
holds a made-up entry in memory: no test touches the PC's credential store.

## Isolated check

Never run a test build against the real data folder: it holds Nelson's accounts, his mail cache
and the changes `Z` lists; his accounts and sign-ins are ix's secrets. The data folder is under
`LOCALAPPDATA`, so a test build with `LOCALAPPDATA` pointed at a new temporary folder has a data
folder, log and one-copy lock of its own, and no accounts. Run it on a throwaway server, never on
`at`:

```powershell
$qa = Join-Path ([IO.Path]::GetTempPath()) ('tuimail-qa-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $qa
$env:LOCALAPPDATA = $qa
$env:MSYS_NO_PATHCONV = '1'   # In Git Bash; otherwise `/` reaches the app as a path.
tmux-throwaway start tuimail-qa -- -s q -x 150 -y 40
ordos -L tuimail-qa pane respawn -k -t q '<worktree>/out/debug/bin/ix.tuimail.exe' ''
ordos -L tuimail-qa pane capture -p -t q
```

The path takes forward slashes. Build with `--name ix/tuimail` to get that name. Before sending
any key, confirm the capture says `No account yet`; if it shows accounts, end the server without
typing. Allow a moment for the first frame. Check what the change touches, and always:

- `/` opens the palette. Typing searches it, Escape closes it, and a command runs as its key
  would. A key read together with others while it's open is typing.
- `/` then `info` shows Repo, Link, Version, Built, Installed and Checkout, and any key closes it.
- `O` opens the settings. A change there is kept in the save (`tuimail.save` in the world's
  saves folder), and comes back at the next start.
- Resize to a narrow window (60 x 15) and a wide one: the panes move without losing the selection.
- `q` quits, and the pane's process is gone.

Mail on the screen is the tests' to show, not this check's: the app has no made-up mail to run on
(`--demo` isn't ported). Shift+drag across a line and paste it in at-terminal itself to check
selection: a `pane capture` doesn't exercise the terminal's. Afterwards `tmux-throwaway end
tuimail-qa`, then remove `$qa` by its full path, after checking it is the `tuimail-qa-*` folder
under the temporary directory.

## Previewing a change for Nelson

Run the test build as above, then put it in his window with `tmux-throwaway show tuimail-qa`.
Before describing it, read what he will see: the shown pane is alive (`#{pane_dead}` is `0`) and
`ordos -L tuimail-qa pane capture -p` shows the case being described. The turn his answer settles
it, end the server.

## Update the existing window

The C ships inside `ix.exe` once the world is born (kb c-world-birth-playbook). Until then, the
`mail` window on each home PC runs the last Rust
release, installed at `C:\Program Files\at-home\tuimail\current`, and nothing merged here reaches
them. The session on the home cluster is romaine-life/tuimail-session's, which runs the image the
Rust last built (TUI-21). Nothing here changes it: it's out of scope until after birth (kb
c-world-house-cluster).

Once tuimail is in `ix.exe`, it moves onto a new release as the Rust did: `tuimail release-ready`
tells the open tuimail over the agents' socket, and it restarts onto the release at the first
moment its window doesn't have the focus and nothing would be lost (no composer, prompt or
question open, no change, draft or send on its way, no sign-in in the browser, no agent's call
unanswered). It says so in the log only (`restarting onto the new release`). The socket is listened
on only while AI agents is on. Restarting what's left on the old release is the agent's to do,
never Nelson's: read the pane back before saying it's updated. Never send `C-c` to it: through the
world it ends tuimail rather than closing the palette.
