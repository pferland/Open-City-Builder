---
name: ocb-headless-scenarios
description: >-
  Build and execute headless scenario tests for OpenCityBuilder. Use when testing
  gameplay mechanics, menu/UI interactions, camera views, lot placement, or rendering
  regressions without manual intervention, and capturing screenshot evidence.
---

# OpenCityBuilder Headless Scenario Testing

This skill guides the creation, execution, and verification of automated headless scenario tests for OpenCityBuilder.

## Workflow Overview

1. **Build the game binary**:
   Always ensure the Linux game binary is compiled with recent changes:
   ```bash
   bash native/scripts/build_linux_game.sh
   ```
   The executable is placed in `native/build/sc4_game_linux` and copied to `bin/open-city-builder`.

2. **Compose the Scenario Script**:
   Create a scenario script in `/tmp/test_<feature>.txt`. A standard template:
   ```text
   wait-region 4000
   open-region New York
   frames 20
   open-city @6,2
   wait-city 2000
   expect-city
   frames 30
   establish
   frames 10
   # Perform actions (buttons, clicks, wheel, etc.)
   btn 0x0991ee39
   frames 10
   tapid 0x09930709
   frames 15
   shot /tmp/feature_test.png
   quit
   ```

3. **Execute the Scenario**:
   Run using the launcher script with the path to the SimCity 4 game data directory:
   ```bash
   bin/open-city-builder "/home/pferland/.local/share/Steam/steamapps/common/SimCity 4 Deluxe/" --script /tmp/test_<feature>.txt > /tmp/scenario.log 2>&1
   ```

4. **Verify Output and Screenshots**:
   * Inspect log for unwired calls or errors:
     ```bash
     grep -E "(UNWIRED|error|assert|fail)" /tmp/scenario.log
     ```
   * Crop or inspect the captured screenshot in `/tmp/feature_test.png` using Python Pillow or ImageMagick.
   * If comparing with reference images, generate a side-by-side diff or composite.

## Detailed Command Reference
See [scenario-commands.md](./references/scenario-commands.md) for all available commands (`open-city`, `tapid`, `sdlclick`, `sdlwheel`, `shot`, `wintree`, `cheat`, etc.).
