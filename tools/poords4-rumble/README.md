# poords4-rumble (WORK IN PROGRESS — UNTESTED)

Goal: DS4 rumble in PS5 homebrew (ProsperoEden) by keeping PoorDS4 for input and
moving the vibration OUTPUT to a resident thread in SceShellUI, which is the only
process that physically drives the DS4 motors on PS5 13.00 (confirmed by the
ds4-vibetest v5–v9 experiments).

Vibration recipe (recipe A, confirmed on 13.00):
  scePadEnablePs4CompatibleMode(h) + scePadSetPS4BcVibrationMode(h,1)
  + scePadSetVibrationMode(h,1) + scePadSetVibration(h,{large,small})

## Components
1. `applier.c` — DONE (compiled, UNTESTED). Injects a detached resident thread
   into SceShellUI that opens the DS4 (recipe A once) and loops receiving 2-byte
   {large,small} UDP packets on 127.0.0.1:9571, applying each with recipe A.
   Based on the validated ds4-vibetest v9 injection technique.
2. Game feeder — TODO. A GOT hook of scePadSetVibration in the game process that
   calls the original and also sends {large,small} to 127.0.0.1:9571.

## Testing — SUPERVISED ONLY
A bad resident thread in SceShellUI can kernel-panic the console. Only launch with
Jesús present and the console reachable. The v9 technique itself is validated.
