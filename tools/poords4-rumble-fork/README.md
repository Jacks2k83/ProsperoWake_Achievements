# PoorDS4 fork con rumble DS4 (Raid-evel) — build para pruebas

Compilado desde el fork de un tercero, **Raid-evel/PoorDS4**, rama
`ds4-rumble-0.3.0` (3 commits sobre PoorDS4 v0.3.0 de ItsBlurf). GPL-3.0.
Fuente: https://github.com/Raid-evel/PoorDS4/tree/ds4-rumble-0.3.0
Detalles del hallazgo: issue https://github.com/ItsBlurf/PoorDS4/issues/65

Qué hace: añade rumble del DS4 en juegos de PS5 escribiendo el report 0x11
crudo por el enlace Bluetooth de la consola; los niveles de motor salen del
audio háptico del juego (sceAudioOut2 tipo 6). Mantiene el altavoz del mando.

Build: ps5-payload-sdk v0.43 + clang-18, POORDS4_DS4_RUMBLE=1, POORDS4_AUTO_WATCH=1.
(Se añadió -Wno-unknown-warning-option por clang-18; sin otros cambios.)
version=0.3.0 build=r52-launch, rumble=game-relay.

SIN PROBAR por nosotros. Probado por el autor SOLO en PS5 13.42 con DS4
054c:09cc (el de Jesús es 054c:05c4; FW 13.00). Riesgos que el autor
reconoce: bloqueos ocasionales del mando y un apagado de consola al cargar
tras reposo. Interruptor de apagado: crear /data/poords4/no-ds4-rumble.
Parar: PoorDS4-rumble-stop.elf.
