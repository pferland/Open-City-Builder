# OpenCityBuilder Headless Scenario Script Commands Reference

Scenarios are text files run using:
```bash
bin/open-city-builder "<PATH_TO_SC4_DATA_OR_STEAM_FOLDER>" --script /path/to/scenario.txt
```

## Navigation & Lifecycle Commands
* `wait-region [MS]`: Wait until the region view is loaded (e.g. `wait-region 4000`).
* `open-region <NAME>`: Switches to the specified region (e.g. `open-region New York` or `open-region Timbuktu`).
* `open-city <NAME | @X,Z>`: Opens a city tile by name or coordinate (e.g. `open-city @6,2` or `open-city "City - New City (14)"`).
* `wait-city [MS]`: Wait until the city has loaded (e.g. `wait-city 2000`).
* `expect-city`: Verifies that a city view is currently active; aborts if not.
* `expect-region`: Verifies that the region view is currently active.
* `establish`: Establishes a newly founded city (equivalent to confirming the establishment dialog).
* `savecity`: Triggers an in-game city save without showing the confirmation modal.
* `regionview`: Returns to region view without prompting to save.
* `quit`: Immediately exits the game cleanly.

## Frame & Timing Commands
* `frames <N>`: Advances the game engine loop by `N` frames (e.g. `frames 30`).
* `wait <MS>`: Waits for specified real-time milliseconds.
* `wait-days <DAYS>`: Advances simulation time by `DAYS` days.
* `simpause` / `simresume`: Pauses or resumes simulation.
* `simspeed <0|1|2>`: Sets speed (0 = Turtle, 1 = Llama, 2 = Cheetah).

## UI, Input & Mouse Commands
* `sdlclick <X> <Y>`: Injects a genuine SDL left mouse button down + up at window coordinate (X, Y).
* `sdlhold <X> <Y> <MS>`: Injects an SDL left mouse button press held down for `MS` milliseconds.
* `sdlwheel <X> <Y> <DELTA>`: Injects an SDL mouse wheel scroll event at window coordinate (X, Y) with delta (e.g. `120` or `-120`).
* `rdrag <X> <Y> <DX> <DY> <MS>`: Injects an SDL right-mouse drag starting at (X, Y) and moving by (DX, DY) over `MS` ms.
* `move <X> <Y>`: Moves cursor to logical view coordinates.
* `tapid <HEX_WIN_ID>`: Locates window by hex ID and injects an SDL click at its center point.
* `where <HEX_WIN_ID>`: Prints bounds and visibility status of a window ID.
* `btn <HEX_BUTTON_ID>`: Injects a button command message (`kGZMsgCommand`, `0x287259f6u`, button ID) directly into `cSC4View3DWin::DoMessage`.
* `viewcmd <HEX_COMMAND_ID> [FLAG]`: Dispatches a view command (e.g. toolbar commands) through `ProcessViewCommand`.
* `mysimpanel`: Toggles the MySim toolbar panel.

## Screenshots & Visual Verification
* `shot <FILEPATH>`: Captures the active framebuffer to a PNG file (e.g. `shot /tmp/output.png`).
* `wintree [DEPTH]`: Dumps the UI window hierarchy tree.

## Debugging & Inspection
* `probe <X> <Y>`: Inspects building and ground properties under view point.
* `lotsrect <X0> <Z0> <X1> <Z1>`: Prints zoned lots in cell bounds.
* `audio`: Prints current radio station, music track, and audio engine state.
* `lua <CODE>` / `alua <CODE>`: Runs Lua snippet in automata or advisor VM.
* `cheat <STRING>`: Invokes an in-game cheat code (e.g. `cheat weaknesspays`).
