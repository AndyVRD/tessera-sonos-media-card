# Sonos Media Card

A [Tessera](https://github.com/MaxGramser/homeassistant_espscreen) tile and card for a Sonos, or any Home Assistant
`media_player`.

- **Tile** (1x1 up to 4x4): the cover alone, the cover beside or over its words, and on larger tiles a progress bar
  and previous / play-pause / next keys.
- **Card** (a tap on the tile): the cover large, title, artist and album, a seek bar with times, transport keys with
  shuffle and repeat, a volume bar with volume down and up, and a **favourites** key.
- **Favourites:** a Sonos reports its favourites (radio stations, playlists) as the player's source list. The key at
  the right end of the volume row lists them; a tap plays one.

The cover comes from Home Assistant's own proxy, so the screen needs no network permission and never reaches the
internet.

## Install

1. In Tessera, add the plugin to a screen with **Add with a link**:
   `https://github.com/AndyVRD/tessera-sonos-media-card`. Let the screen build once.
2. In **Layout**, place the **Sonos Media Card** tile where you want it, and pick your Sonos under **Player**.
3. The screen must be allowed to perform Home Assistant actions (the ESPHome integration's option, which Tessera turns
   on when it adds the screen).

## Notes

- The list under the favourites key is the player's source list, so it may also hold inputs such as TV or line-in.
- Play, mute, shuffle, repeat and the volume bar are shown at once and confirmed by the player's answer.
- Keys appear only when the player reports the feature (`supported_features`).
- A long title or artist rolls by on the card.

## Privacy

The screen asks Home Assistant for the player's state and cover and sends it the keys you tap. The manifest asks for
no network permission.

## Licence

MIT, see [LICENSE](LICENSE).
