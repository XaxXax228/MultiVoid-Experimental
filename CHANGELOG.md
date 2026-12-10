# 0.9.60320

## ATV

- The other player now sits at the height of the driver's saddle or rear rack. The normal standing pose returns after dismount.
- The other player can see the handlebars turn as the driver steers.
- For supported models, the driver's hands follow the handlebars in the pose seen by the other player.
- Both players need b60320 for Voices of the Void 0.9.0n.

## Квадроцикл

- На экране напарника водитель сидит на переднем сиденье, пассажир — на заднем багажнике. После выхода возвращается обычная поза.
- Напарник видит, как водитель поворачивает руль.
- На совместимых моделях кисти водителя следуют за рулём на экране напарника.
- Хосту и всем гостям нужен мод b60320 для Voices of the Void 0.9.0n.

# 0.9.60319

## WIP

- Two players can ride one ATV. With a driver aboard, approach the stopped or slow-moving ATV and press **Use** (**E** by default) to take the rear seat. Press **Use** again to get off. The passenger dismounts automatically when the driver gets off.
- Compatible player models use the game's Omega Kerfur seated pose for the driver and passenger. Other passenger models use a fallback pose.

## В разработке

- На одном квадроцикле можно ехать вдвоём. Когда водитель сидит за рулём, подойдите к остановившемуся или медленно едущему квадроциклу и нажмите **Использовать** (**E** по умолчанию), чтобы занять заднее место. Повторное нажатие или выход водителя освобождает место.
- На совместимых моделях водитель и пассажир используют штатную позу Омега Керфура. Для других моделей пассажира предусмотрена запасная поза.

All players in a lobby need **b60319** for Voices of the Void **0.9.0n**. У всех участников лобби должна быть сборка **b60319** для **0.9.0n**.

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
- Guests can feed held items directly into the woodchipper. The grinding sound and particles follow the host.
- The cloaking panel from Falling Sky shows the same captured surface, light fade, and sound when either player uses it. Guests joining later receive the last capture.
- Day 37's Peeking UFO now appears and flies away for both players. Either player can activate it by entering the signal room.
- Day 38's Rozital ship flyover and its sound follow the host's flight phase, including for guests who join during the event.
- Day 39's Hole opening now shares the open entrance, lower chamber, patrol, and Igetis sequence. Guests can activate the opening from the signal room.

## Improved

- Guests receive the host's super-fog density when the fog forms, while it clears, and when they join during the event. Joining leaves the host's encounter roll intact.

## Known issues

- The initial Falling Sky flash and nearby physics impulse follow the host's local scene.
- Combat and targeting in the random battle, the optional visitor in super fog, and some photo, damage and reputation effects in the story encounters still need multiplayer verification.
- Several other story, signal, and player-triggered encounters have incomplete coverage. The detailed event audit contains spoilers. [Event audit](https://github.com/XaxXax228/MultiVoid-Experimental/blob/v0.9.60318/EVENT_SYNC_AUDIT.md)
- Install the updated **0.9.60318** package on the host and all guests. It runs on **Voices of the Void 0.9.0n**. The Linux installer uses Wine or Proton. Linux gameplay was outside this release's Windows multiplayer tests.

# 0.9.60317

- Share microwave presets, door, power, countdown, and cooking results. The host runs the stock cooking logic.
- Synchronize the living Erie across peers, including position, removal, and an active creature when a guest joins.
- Add GitHub issue drafts and a clipboard action to the **F1 → Report a bug** form. Diagnostics can be saved as a separate local ZIP.
- Update the multiplayer protocol to **60317** for **Voices of the Void 0.9.0n**. The host and all guests need the same build.

- Синхронизированы настройки, дверца, питание, таймер и результат готовки в микроволновке. Готовку рассчитывает игра хоста.
- Добавлена синхронизация живой Эйри при появлении, перемещении и исчезновении. Подключившийся гость получает уже живущую в мире Эйри.
- В меню **F1 → Сообщить об ошибке** можно заполнить отчёт, открыть черновик на GitHub и скопировать текст. ZIP с диагностикой сохраняется отдельно на компьютере.
- Сетевой протокол обновлён до **60317**. Сборка предназначена для **Voices of the Void 0.9.0n**. Хосту и гостям нужна одинаковая версия.
