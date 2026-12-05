# Howling Hoofprints regression

The control and candidate used the installed Windows Voices of the Void 0.9.0n map in disposable profiles. The host and primary guest each used 70 ms outbound delay and 1% synthetic packet loss. The candidate added a second guest to observe delivery at a distance.

The guest moved to the centre of the stock shack box while the host remained 2,124 cm away. The fixture turned off incidental collision on the host's remote puppets for the crossing. It left the native box active and began with one shot in each game. All three candidate processes resolved `trigger_sound3_2` at (33367, 3672, 13561), with `halloweenAmb_8`, gain 2 and attenuation `att_far_noAO`.

| Run and stage | Host shots / sound starts | Entering guest shots / sound starts | Second guest shots / sound starts |
|---|---:|---:|---:|
| Published b60317, guest entry | 1 / 0 | 0 / 1 | — |
| b60318 RC5, guest entry at the box centre | 0 / 1 | 1 / 1 | 1 / 1 |
| b60318 RC5, guest leaves and enters again | 0 / 1 | 1 / 1 | 1 / 1 |
| b60318 RC5, guest starts a fresh process and rejoins | 0 / 1 | 0 / 0 | — |

The host logged one fallback dispatch and sent one sound cue. Both ready guests logged one native sound dispatch. The second guest was 97,454 cm from the emitter. The restarted guest loaded disabled collision and zero remaining shots. The test measured engine playback state and cold guest recovery. A cold host restart and speaker output remain unmeasured.

| Build | DLL SHA-256 | Lab run |
|---|---|---|
| Published b60317 | `AA336C2D21EA925671714F4653DACBC6BC638E955DE058C25FECE991805F801B` | `experimental-HowlingHoofprints-20261206-015027624` |
| b60318 RC5 | `67B8757EB07DFFA8BBA88EF7EE56FC0F32F5FF3A43C626B9CEA30945722D3CB9` | `experimental-HowlingHoofprints-20261206-015732336` |
