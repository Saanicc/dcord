# Headsets

Dcord has its own USB audio and Bluetooth support, so it can use headsets the PS5 cannot use
for apps.

## USB headsets and DACs

1. Plug the headset, microphone or DAC into the PS5.
2. Join a call and choose it under **Audio** (or leave **Automatic**). See
   [Audio devices](audio.md).

**Settings → Headsets → USB headset** decides which USB devices Dcord takes:

| Mode | What it does |
|---|---|
| **Automatic** (default) | Uses USB headsets the PS5 can't use itself. |
| **Always** | Also takes headsets the PS5 supports, during calls. Experimental. |
| **Manual** | Uses only the device you pick in **USB headset device**. Experimental. |
| **Off** | Leaves USB audio to the PS5. Devices stay listed. |

!!! tip
    Separate Input and Output work: for example a USB mic for Input and a DAC for Output.
    A mic-only device can only be Input.

## Bluetooth headsets

The PS5's built-in Bluetooth can't carry headset audio for apps, so Dcord uses a **USB
Bluetooth adapter** plugged into the PS5.

### Pair a headset

1. Plug the USB Bluetooth adapter into the PS5.
2. Open **Settings → Headsets** and turn **Bluetooth** on. The row shows the adapter once it
   starts.
3. Select **Bluetooth headset**. Put the headset in pairing mode.
4. Press <kbd>Square</kbd> (**Search**). Dcord searches for 30 seconds.
5. Select the headset and press <kbd>Cross</kbd> (**Connect**). It shows **Pairing…**, then
   **Connected**.

A paired headset reconnects by itself when Bluetooth turns on. To use another one, disconnect
the current one first. <kbd>Triangle</kbd> (**Forget**) removes a pairing.

### Call quality

The **Bluetooth headset** row shows how it is working:

- **Sound and mic in high quality**: AirPods-style headsets that keep good sound in calls.
- **Calls switch it to hands-free**: music quality outside calls, hands-free in calls.
- **Hands-free for this call**: phone-quality sound with the headset's mic.

**Bluetooth call mode** (Settings → Headsets, or the overlay's **Headset** tab) chooses
**High quality** (default) or **Low latency**, which uses hands-free mode for less delay.

Mic support depends on the headset. If its mic does not start, calls use hands-free.

## Game sound

With a headset as Output, the game plays there too and the TV can stay silent. See
[Game sound and the TV](audio.md#game-sound-and-the-tv).

Problems? See [Troubleshooting → Voice](../help/troubleshooting.md#voice).
