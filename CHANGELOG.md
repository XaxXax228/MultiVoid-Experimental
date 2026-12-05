# 0.9.60318

## Added

- Guests can start two scheduled encounters by entering their trigger areas while the host is elsewhere. Entering together spends one shared trigger.
- A guest can trigger the one-time howl at the abandoned shack. The game plays the sound from its original location with its normal distance falloff.
- The White Door now opens and lights up in the same place for everyone. A guest can make it close by approaching it.

## Fixed

- A visiting ship could appear fully lit for the host while staying dark for guests. Its material and light now follow the host through arrival and departure.
- Guests now see the fossil hounds in the random battle alongside the gray boars the host spawned.
- A guest who joined an active special-signal countdown could run a second countdown. The host now owns expiry and cancellation. The guest receives the host's cancellation email.
- The gear encounter now shows the same meshes in the same positions and plays the same loop. A guest waking locally can no longer clear the shared scene ahead of the host.

## Improved

- Guests receive the host's super-fog density when the fog forms, while it clears, and when they join during the event. Joining leaves the host's encounter roll intact.

## Known issues

- Combat and targeting in the random battle, the optional visitor in super fog, and some photo, damage and reputation effects in the story encounters still need multiplayer verification.
- Several other story, signal, and player-triggered encounters have incomplete coverage. The detailed event audit contains spoilers. [Event audit](https://github.com/XaxXax228/MultiVoid-Experimental/blob/v0.9.60318/EVENT_SYNC_AUDIT.md)
- Everyone in a lobby needs build **60318** and **Voices of the Void 0.9.0n**. The Linux installer uses Wine or Proton. Linux gameplay was outside this release's Windows multiplayer tests.

### Multiplayer follow-up

A host and guest ran the released b60318 DLL in isolated 0.9.0n games with 70 ms outbound delay and 1% packet loss per peer. The test fired the stock story rows directly and exercised their location triggers where applicable. [Story event names and days](https://votv-ru.fandom.com/ru/wiki/События/Сюжетные_события)

- **Falling Sky (Gray Cloaking Panel).** After a host-triggered fall, the resulting plate appeared on both peers and settled in the same position. The fall controller and impact flash appeared only on the host. The landed plate's native Use action started its surface-capture animation and sound only on the interacting peer, in both directions. [Gray Cloaking Panel](https://voicesofthevoid.wiki.gg/wiki/Events/Random#Gray_Cloaking_Panel)
- **Day 37, Peeking UFO.** The guest entered the trigger in the signal room while the host stayed outside it. The UFO appeared and flew away in the host's world. The guest had no UFO actor throughout the encounter.
- **Day 38, Rozital ship.** The mothership appeared and its hull moved on the host. The guest had no mothership actor during the observed flyover.
- **Day 39, Opening of the Hole.** A guest entering the trigger started the scene on the host. Both peers received the surface device and four beacons. The bottom chamber and patrol controller were present only on the host.

# 0.9.60317

- Share microwave presets, door, power, countdown, and cooking results. The host runs the stock cooking logic.
- Synchronize the living Erie across peers, including position, removal, and an active creature when a guest joins.
- Add GitHub issue drafts and a clipboard action to the **F1 → Report a bug** form. Diagnostics can be saved as a separate local ZIP.
- Update the multiplayer protocol to **60317** for **Voices of the Void 0.9.0n**. The host and all guests need the same build.

- Синхронизированы настройки, дверца, питание, таймер и результат готовки в микроволновке. Готовку рассчитывает игра хоста.
- Добавлена синхронизация живой Эйри при появлении, перемещении и исчезновении. Подключившийся гость получает уже живущую в мире Эйри.
- В меню **F1 → Сообщить об ошибке** можно заполнить отчёт, открыть черновик на GitHub и скопировать текст. ZIP с диагностикой сохраняется отдельно на компьютере.
- Сетевой протокол обновлён до **60317**. Сборка предназначена для **Voices of the Void 0.9.0n**. Хосту и гостям нужна одинаковая версия.
