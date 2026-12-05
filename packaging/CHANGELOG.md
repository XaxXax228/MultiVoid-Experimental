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
