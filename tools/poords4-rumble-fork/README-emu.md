# PoorDS4 rumble fork — variante EMULADOR (Eden)

Base: fork Raid-evel/PoorDS4 rama `ds4-rumble-0.3.0` (sobre v0.3.0), con un
cambio nuestro en el supervisor de rumble (`payload/ds4_rumble.h`).

## Problema que resuelve
El fork original deriva la vibración del DS4 del AUDIO háptico (sceAudioOut2
tipo 6), que usan los juegos nativos de PS5 (Astro Bot). En ProsperoEden el
convertidor de audio háptico NUNCA se engancha (`haptic_hooks=0`,
`libaudio2=0x0`), así que no vibra, aunque la captura de `scePadSetVibration`
del emulador SÍ funciona (GAME RUMBLE relay, ~178 valores no nulos).

## Cambio
Nuevo "modo pad" en `ds4_rumble_poll()`: alimenta el escritor Bluetooth
(`ds4_bt_writer_feed(strong,weak)`, que ya funciona) directamente con los
motores de la última petición `scePadSetVibration` del juego
(`wireless_ds4_game_rumble_request`, lectura no destructiva), en vez del
convertidor de audio. Sin "shaping" (eso es para valores de audio).

- **Por defecto: modo pad (emulador).** Ideal para Eden.
- Para volver a la vía de audio háptico original (juegos nativos), crear el
  fichero `/data/poords4/ds4-rumble-audio` antes de lanzar.
- Kill switch de rumble sin cambios: `/data/poords4/no-ds4-rumble`.
- Log nuevo al arrancar: `DS4 RUMBLE source=pad (scePadSetVibration)`.
  Reporte periódico: `DS4 RUMBLE(pad) peak large=.. small=.. values_taken=..`.

## Ficheros
- `PoorDS4-rumble-emu.elf` — el bridge con rumble en modo pad.
- `PoorDS4-rumble-emu-stop.elf` — el stop (idéntico al stop del fork).
- `src-emu/ds4_rumble.h` — el supervisor modificado.

Uso igual que el fork: DS4 despierto y asignado a su usuario, parar el PoorDS4
normal antes, lanzar a mano desde Payload Manager, parar con el -stop.
