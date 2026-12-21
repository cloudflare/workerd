# Use-case diagram source

This is the editable source for the three simplified flat diagrams in
`src/use-cases/`, which the landing inlines. All frames are 640 × 360 (16:9).

- **Durable Agents:** a client (a chat bubble with typing dots) talks to an
  agent, which saves and restores its memory, and says ASLEEP while it sleeps. Saved
  memory stays visible when the agent sleeps. The typing dots move on a sine
  wave, each a sixth of a cycle behind the last (`TYPE_PERIOD`,
  `TYPE_AMPLITUDE`); under reduced motion they sit on the baseline.
- **Real-time applications:** three clients (user tiles with an avatar, from the
  user's scene) share one room; an update travels along the bus to the room,
  whose square fills, and then out to every client.
- **Sharded applications:** three clients (a bank each, from the user's scene,
  with a band in the client's colour) each connect to their own shard.
  Matching colors identify each pair. Shards are Durable Objects, not separate
  physical machines.

## Edit

Edit `build.py` for layout, shapes, labels, colors, and animation timings.
`scene()` contains the three compositions. `user_tile()` draws the Real-time
clients. `bubble()` draws
the Durable Agents client and `bank()` the Sharded applications clients.

Every stroke is one weight: 1px on screen at any size (`vector-effect:
non-scaling-stroke`), matching the landing's 1px rules wherever the card
scales the image. Figma ignores `vector-effect`, so `--figma DIR` writes stills
with a plain `FIGMA_STROKE` of 1.32 (1px at the 1512-wide card's scale). The
exception is a moving dot's outline: Chrome repaints a moving element with a
non-scaling stroke every frame, so dots use `PACKET_STROKE`, 1px in the
1512-wide card and scaling with it.

Each SVG as drawn is the still shown under reduced motion. Its motion is CSS
keyframes on `opacity` and `transform` only, in its own `<style>`, run only
under `prefers-reduced-motion: no-preference`; browsers run these without
repainting, which an `<img>` can't, so the landing inlines the files. A fill
that switches is a fill rectangle under the box's outline whose opacity
changes. The generator reads the committed `public/fonts/PaperMono-Regular.otf`
font and converts labels to paths, so the SVGs have no external font, image,
or script dependencies. For Figma, use the `--figma` stills.

## Regenerate

From the repository root, using Python 3.10 or newer:

```sh
python3 -m venv artwork/use-cases/.venv
artwork/use-cases/.venv/bin/python -m pip install -r artwork/use-cases/requirements.txt
artwork/use-cases/.venv/bin/python artwork/use-cases/build.py
```

This writes three SVGs to `src/use-cases/`. Add
`--figma ~/Downloads/workerd-figma` to also write the three stills for Figma. Run `npm run dev` and
open `/landing/` to review them on the page.

The scene timelines are written in base seconds matched to the hero animation
above them on the landing (`workerd-animated.svg` at its 2× speed): a dot
crosses one hop in 2.5 s (`HOP`) and turns round after 0.4 s (`TURN`), in a
14 s loop. `SPEED` (2) plays them twice as fast: 1.25 s per hop, a 0.2 s turn,
a 7 s loop, and 0.42 s per typing-dot cycle. The page SVGs draw each scene at
95% (`SCENE_SCALE`) for room in the card; the Figma stills are full size. The
timings illustrate the flow and are not performance measurements. Change
the generator's timing constants to change the animation.
