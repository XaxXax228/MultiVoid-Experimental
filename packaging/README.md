# MultiVoid Experimental Sync b60319

Unofficial co-op fork for **Voices of the Void 0.9.0n**. Pelmentor created the original MultiVoid. Everyone in a lobby needs **b60319**. Check the build shown by **MULTIPLAYER** and in the server browser.

## What the mod does

Play in a group of up to four. One player hosts a save and friends can join from the lobby browser or by IP. You can operate the satellite dishes together and use text or positional voice chat.

- **Two-player ATV (WIP).** With a driver aboard, press Use (E by default) to take the rear seat. Both seats use the Omega Kerfur pose on compatible models.
- **Shared world.** Time, weather, supported events, daily tasks, and the economy follow the host. Players can trade, carry, and use items together.
- **Base equipment.** The mod shares workbench crafting, construction, miners, equipment upgrades, camera names, printed photographs, and completed drawing strokes.
- **Event changes.** See CHANGELOG.md for the guest-trigger, signal and random-event fixes in this build.
- **Bug reports.** Open **F1 → Report a bug → Report** to write a report. You can review a draft in GitHub Issues, copy the text, or save a local diagnostics ZIP.

## Что делает мод

Играйте в кооперативе до четырёх человек. Один игрок загружает сейв, остальные подключаются через список лобби или напрямую по IP. Можно вместе работать с антеннами, пользоваться текстовым и позиционным голосовым чатом.

- **Поездка вдвоём (WIP).** Когда водитель уже за рулём, нажмите «Использовать» (E по умолчанию), чтобы занять заднее место. На совместимых моделях обе посадки используют позу Омега Керфура.
- **Общий мир.** Время, погода, поддерживаемые события, ежедневные задания и экономика следуют за миром хоста. Игроки могут обмениваться предметами, переносить их и использовать вместе.
- **Оборудование базы.** Синхронизируются крафт, строительство, майнинг-фермы, улучшения оборудования, имена камер, фотографии и завершённые штрихи рисунков.
- **События.** Изменения в активации сюжетных событий гостем, сигналах и случайных событиях перечислены в CHANGELOG.md.
- **Отчёты об ошибках.** Откройте **F1 → Сообщить об ошибке → Отчёт**, чтобы заполнить форму. Черновик можно открыть на GitHub, текст можно скопировать, а диагностику сохранить в локальный ZIP.

Keep one MultiVoid package enabled per mod-manager profile. Build **b60319** requires an update on the host and all guests. [GitHub downloads](https://github.com/XaxXax228/MultiVoid-Experimental/releases/tag/v0.9.60319).

Оставьте в профиле менеджера один активный пакет MultiVoid. До входа в лобби обновите мод у хоста и всех гостей. [Загрузки GitHub](https://github.com/XaxXax228/MultiVoid-Experimental/releases/tag/v0.9.60319).

## English

- **Thunderstore.** Create a new Voices of the Void profile in Thunderstore Mod Manager or r2modman. Install `MultiVoid_Experimental_Sync` and its `Thunderstore-unreal_shimloader-1.1.7` dependency. For a downloaded ZIP, use **Settings → Import local mod**. Start modded from that profile. Before updating or uninstalling, copy the game's `Saved/SaveGames` and the fork's `shimloader/mod/XaxXaxTeam-MultiVoid_Experimental_Sync` directory outside the managed profile. The latter holds `coop_players`, the identity key, server bookmarks and settings. The manager can delete the mod folder on removal. Disable the mod if you want to stop loading it and keep its files in place.
- **Windows x64.** Run the setup EXE, select the folder containing `VotV.exe`, and click **Install / repair**. Start from the **MultiVoid Experimental** desktop shortcut. Run setup again to update, repair, or uninstall.
- **Linux x64 — experimental.** Extract the archive and run `./multivoid-installer` from a terminal. Select the game folder, Wine or Proton via `umu-run`, and the prefix. This works with an extracted non-Steam game. Start **MultiVoid Experimental** from the applications menu. Run `./multivoid-installer --uninstall` to remove it. With a custom profile, pass `--profile PATH` again.

The standalone installers use a private copy of the game and need about 8 GiB. First installation downloads the pinned loader from Thunderstore. For an offline install, pass `--loader-archive PATH` with the official 1.1.7 ZIP. Standalone uninstall preserves saves, guest inventories and user-created files. The unchanged game installation remains available in its original folder.

## Русский

- **Thunderstore.** Создайте новый профиль Voices of the Void в Thunderstore Mod Manager или r2modman. Установите `MultiVoid_Experimental_Sync` с зависимостью `Thunderstore-unreal_shimloader-1.1.7`. Для загруженного ZIP выберите **Settings → Import local mod**. Запустите игру с модами из этого профиля. Перед обновлением или удалением скопируйте папку `Saved/SaveGames` и каталог форка `shimloader/mod/XaxXaxTeam-MultiVoid_Experimental_Sync` за пределы профиля. В каталоге форка хранятся `coop_players`, ключ игрока, список серверов и настройки. Менеджер может удалить этот каталог при удалении мода. Если нужно только выключить мод, отключите его в профиле. Так его файлы сохранятся на месте.
- **Windows x64.** Запустите установщик, укажите папку с `VotV.exe` и нажмите **Install / repair**. Запускайте игру через ярлык **MultiVoid Experimental**. Для обновления, восстановления или удаления снова запустите установщик.
- **Linux x64 — экспериментально.** Распакуйте архив и запустите `./multivoid-installer` в терминале. Выберите папку игры, Wine или Proton через `umu-run` и префикс. Подходит распакованная игра вне Steam. Запускайте **MultiVoid Experimental** из меню приложений. Для удаления выполните `./multivoid-installer --uninstall`. Если при установке задали `--profile PATH`, укажите тот же путь.

Автономные установщики создают отдельную копию игры и требуют около 8 ГиБ. При первой установке загрузчик скачивается с Thunderstore. Для установки без сети передайте официальный ZIP 1.1.7 через `--loader-archive PATH`. При удалении сохраняются сейвы, инвентари гостей и пользовательские файлы. У всех участников лобби должна быть сборка **b60319**.

## Credits and licenses

- Original project by Pelmentor and contributors. [MultiVoid source](https://github.com/VOTV-MP/Multivoid), [original Thunderstore listing](https://thunderstore.io/c/voices-of-the-void/p/Pelmentor/Multivoid/).
- The fork's code is MIT. See `LICENSE` and `THIRD-PARTY-NOTICES.md` for the binary's third-party licenses. This distribution excludes the third-party `scientists.pak` and its previews. Stock player models remain available.
- The supported loader is [Thunderstore unreal-shimloader 1.1.7](https://thunderstore.io/c/voices-of-the-void/p/Thunderstore/unreal_shimloader/v/1.1.7/), which supplies RE-UE4SS. Its package is downloaded directly from Thunderstore by the standalone installers.
