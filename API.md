# Chroma API and Collaborate mode

Scripts, agents and other people can work on the image open in a running Chroma while you watch it change.
It works like Forma's Collaborate mode.

## Local API

At start Chroma listens on a socket only your user can open:
`$XDG_RUNTIME_DIR/chroma-api.sock`. If another Chroma already holds that socket, it uses `chroma-api-<pid>.sock` instead
(`$CHROMA_API_SOCKET` picks another path). Calls work on the image the window shows.
Turn it on or off with **Collaborate > Local API**. **Collaborate > Copy API Socket Path** copies the socket's path.

```sh
chroma-api help                                    # every method and its parameters
chroma-api call doc.info
chroma-api call draw.rect '{"rect": [10, 10, 200, 100], "color": "#ff8000"}'
chroma-api eval build.js                           # JavaScript run inside Chroma, one History step
chroma-api image out.png --max-side 512            # the image, flattened
chroma-api screenshot view.png --width 1280        # the canvas as you see it
chroma-api watch                                   # one line per change
```

From Python, the client works as a module:

```python
from chroma_api import Chroma
c = Chroma()
c.layer.add(name="Notes")
c.draw.text(text="Hello", x=20, y=20, size=32, color="red")
c.effect.apply(name="Gaussian Blur", params={"radius": 4})
```

## Protocol

Messages are newline-delimited JSON (one UTF-8 object per line):

| | |
|---|---|
| request | `{"id": any, "method": "group.name", "params": {...}}` |
| answer  | `{"id": same, "result": ...}` or `{"id": same, "error": "text"}` |
| subscribe | `{"id": n, "subscribe": true}`, then `{"event":"changed","rev","what"}` after every change to the image the window shows |
| identify | `{"name": "..."}`: who the steps this connection makes are credited to in the History (default `API`; `chroma-api --name`, or `$CHROMA_API_NAME`) |

- **History:** each editing call is one History step named `API: <method>`. `op.begin` / `op.commit` / `op.cancel`
  group several calls into one step. A call that fails changes nothing.
- **Scripts:** `script.eval {code}` runs JavaScript with `chroma.<group>.<method>(params)` and `log(...)`. The whole run
  is one History step, and a run that throws is undone. It answers `{value, log}`.
  **Collaborate > Script Console** (Ctrl+Alt+J) is the same thing inside the app.
- **Values:** coordinates are image pixels, (0, 0) top left; layer 0 is the bottom one and `layer` (when a method takes
  it) defaults to the active layer. Rectangles are `[x, y, width, height]`, points `[x, y]`. Colours are `"#rrggbb"`,
  `"#rrggbbaa"`, a name (`"red"`) or `[r, g, b, a?]` (0-255); left out, the draw methods use the primary colour.
  Images travel as base64 (PNG in answers; anything Qt reads in requests).
- **Drawing** happens inside the selection, unless `clip` is false.

## Methods

| Method | Parameters | What it does |
|---|---|---|
| `api.help` | `{}` | Every method: its parameters and what it does. |
| `api.version` | `{}` | The protocol version and the application. |
| `color.get` | `{}` | The primary and secondary colours. |
| `color.set` | `{primary?, secondary?}` | Sets the primary and/or secondary colour. |
| `doc.export` | `{path}` | Writes the image to a file (by extension; .ora keeps the layers) and leaves the image's own file as it is. |
| `doc.info` | `{}` | Size, layers, file, selection and what Undo and Redo would do. |
| `doc.list` | `{}` | The open images: [{index, name, file, current, modified, shared}]. |
| `doc.new` | `{width, height, background?: colour or "transparent" (default white)}` | Opens a new image; answers its index. |
| `doc.open` | `{path}` | Opens an image file (or shows it, when it is open already); answers its index. |
| `doc.save` | `{path?}` | Saves the image (to its own file when no path is given). .ora keeps the layers; other formats save it flattened. |
| `doc.select` | `{index}` | Shows that image (the one the calls work on from now). |
| `draw.ellipse` | `{rect:[x,y,w,h], color?, style?: fill\|outline\|both, fillColor?, lineWidth?=2, layer?, antialias?=true, clip?=true}` | Draws an ellipse inside the rectangle. |
| `draw.erase` | `{layer?}` | Makes the selection (or the whole layer) transparent. |
| `draw.fill` | `{color?, layer?}` | Fills the selection (or the whole layer) with a colour. |
| `draw.line` | `{points:[[x,y], ...], color?, lineWidth?=2, layer?, antialias?, clip?}` | Draws a line through the points. |
| `draw.polygon` | `{points:[[x,y], ...], color?, style?: fill\|outline\|both, fillColor?, lineWidth?=2, layer?, antialias?=true, clip?=true}` | Draws a closed polygon. |
| `draw.rect` | `{rect:[x,y,w,h], color?, style?: fill\|outline\|both, fillColor?, lineWidth?=2, layer?, antialias?=true, clip?=true}` | Draws a rectangle. |
| `draw.text` | `{text, x, y, size?=24 (px), font?, bold?, italic?, underline?, strike?, align?: left\|center\|right, spacing?=0, warp?: none\|arc\|circle\|wave\|curve, bend?=50, flip?, center?:[x,y], radius?, angle?=-90, curve?:[[x,y] x4], color?, layer?, antialias?, clip?}` | Writes text; x, y is its top left corner (top centre / right with align). `warp` lays it along a path: arc and wave bend it by `bend` (-100..100); circle runs it round `center` at `radius`, anchored at `angle` degrees (-90 = top); curve follows the cubic Bézier `curve` (start, control, control, end). `flip` hangs it under the path (on a circle it then runs anticlockwise, for the bottom of a badge). |
| `effect.apply` | `{name, params?: {key: value}, layer?}` | Applies an adjustment or effect as its menu item does (effect.list names them and their parameters; the ones not given keep their defaults). Curves: [[in, out], ...]; anchor points: [[x, y], ...]; choices: an index or the name. |
| `effect.list` | `{}` | Every adjustment and effect, with its parameters {key, label, type, min, max, default, choices}. |
| `history.jump` | `{index}` | Goes back or forward to that step (0: the start). |
| `history.list` | `{}` | Every step, oldest first: {steps: [{name, author}], index} (index: the current step; the ones after it are undone). |
| `history.redo` | `{}` | Redoes the last undone step. |
| `history.undo` | `{}` | Undoes the last step. |
| `image.canvasSize` | `{width, height, anchor?: center\|top\|bottom\|left\|right\|topleft\|..., background?}` | Changes the canvas size, keeping the pixels where the anchor says; new background pixels get `background` (default: the secondary colour) on the bottom layer, transparent on the others. |
| `image.crop` | `{rect?:[x,y,w,h]}` | Crops to the rectangle (default: the selection's bounds). |
| `image.flatten` | `{}` | Merges every layer into one. |
| `image.flip` | `{direction: horizontal\|vertical}` | Flips the whole image. |
| `image.get` | `{maxSide?, rect?:[x,y,w,h]}` | The flattened image as base64 PNG: {png, width, height}. |
| `image.resize` | `{width, height, resample?: smooth\|nearest}` | Resizes the image (every layer). |
| `image.rotate` | `{angle: 90\|180\|270\|-90}` | Rotates the whole image clockwise. |
| `layer.add` | `{name?, at?, image?: base64, x?, y?}` | Adds a layer (above the active one, or at index `at`), empty or with an image placed at x, y; answers its index. |
| `layer.delete` | `{layer?}` | Deletes a layer (not the last one). |
| `layer.duplicate` | `{layer?}` | Duplicates a layer; answers the copy's index. |
| `layer.get` | `{layer?, rect?:[x,y,w,h]}` | A layer's pixels as base64 PNG: {png, width, height}. |
| `layer.list` | `{}` | Every layer, bottom first: {index, name, visible, opacity (0-255), blend, alphaMask, active}. |
| `layer.merge` | `{layer?}` | Merges a layer into the one below it. |
| `layer.move` | `{layer?, to}` | Moves a layer to another index. |
| `layer.put` | `{image: base64, layer?, x?, y?, mode?: over\|replace}` | Draws an image onto a layer at x, y: blended over what is there, or replacing it (transparency included). |
| `layer.select` | `{layer}` | Makes that layer the active one (what tools and effects work on). |
| `layer.set` | `{layer?, name?, visible?, opacity? (0-255), blend?, alphaMask?}` | Changes a layer's properties. blend: Normal, Multiply, Additive, Color Burn, Color Dodge, Reflect, Glow, Overlay, Difference, Negation, Lighten, Darken, Screen, Xor. |
| `op.begin` | `{name}` | Starts one History step that the calls until op.commit share. |
| `op.cancel` | `{}` | Throws away everything since op.begin. |
| `op.commit` | `{}` | Ends the step op.begin started. |
| `script.eval` | `{code}` | Runs JavaScript with chroma.<group>.<method>(params) (or chroma.call(method, params)); log(...) is answered as {value, log}. Everything it changes is one History step; an exception undoes it. |
| `selection.all` | `{}` | Selects the whole image. |
| `selection.clear` | `{}` | Deselects. |
| `selection.get` | `{}` | The selection: {bounds: [x,y,w,h], polygons: [[[x,y], ...], ...]}, or null when there is none. |
| `selection.invert` | `{}` | Selects what is not selected. |
| `selection.set` | `{rect \| ellipse \| polygon \| polygons, mode?: replace\|add\|subtract\|intersect\|xor}` | Selects a shape (rect and ellipse: [x,y,w,h]; polygon: [[x,y], ...]), or combines it with the selection. |
| `session.chat` | `{text}` | Says something to everyone in the session (it shows in their status bar). |
| `session.host` | `{port?=47801, password, name?}` | Shares the current image on the LAN (as Collaborate > Host Session). |
| `session.info` | `{}` | The LAN session: mode, port, revision, people, and the local API's socket. |
| `session.join` | `{address, port?=47801, password, name?}` | Joins a LAN session (answers at once; session.info tells when joined, and the image opens in a tab). |
| `session.leave` | `{}` | Stops hosting, or leaves the session. |
| `view.screenshot` | `{path?, width?, height?, window?: false}` | The canvas as you see it (or the whole window) as a PNG: written to path, or answered as base64 in "png" (remote callers: always base64, the shared image only, while the host shows it). |
| `view.zoom` | `{zoom? (1 = 100%), fit?: true, rect?:[x,y,w,h]}` | Zooms the view (to a factor, to fit the window, or onto a rectangle); answers {zoom, visible}. |

`chroma-api help` (or `api.help`) lists the same at run time.

## History

The History window works as before, with one addition: once more than one person or client has worked on an image,
every step carries the name of whoever made it (a coloured tag, the same colour for a name everywhere).
- Your own steps carry your Collaborate name (**Collaborate > Your Name...**; your login name until you choose one).
  Steps from a session peer carry that peer's name, and steps from an API client carry the name the client gave.
- In a session, a guest's History lists the shared image's history, which the host keeps, and a click on any step, or
  Undo and Redo, moves everyone there.

## Collaborate (LAN)

1. **Host Session...** shares the current image on a TCP port (default 47801; Forma uses 47800) with a password.
2. Other people pick **Join Session...** with your address, the port and the password. The shared image opens in a tab
   of its own, named after it and its host.

How a session works:

- **Changes:** everyone edits with the normal tools.
  - The host's image is authoritative. Each change, from the host or a guest, becomes a new revision, and the whole
    image is sent to every guest (layers unchanged since the last revision are not compressed again).
  - A guest whose change was built on an out-of-date revision has it turned down and receives the current image.
  - What comes in while you are in the middle of a stroke, or have a dialog open, waits until you are done.
  - Each person keeps working on the layer they have in hand, as long as the layers stay the same.
- **Undo:** a guest's Undo and Redo, and clicks in its History, are carried out by the host on the shared image.
- **Seeing each other:** what each person sees of the image is outlined in the others' canvas, and where they point is
  drawn with their name and tool. **People** jumps your view to what someone else sees.
- **Messages:** **Send Message** shows text in everyone's status bar.
- **Ending:** **Stop Hosting** (or closing the shared image) ends the session for everyone; a guest's copy stays open
  as an image of its own. A guest leaves with **Leave Session** or by closing the tab.

Scripts and agents on other machines join as API clients; their calls work on the shared image:

```sh
chroma-api --host 192.168.1.20 --password ... call draw.ellipse '{"rect": [0, 0, 50, 50]}'
```

### Security

- The password is never sent. Peers prove they know it with HMAC-SHA256 over a random nonce, and a wrong password is
  answered only after a delay.
- Remote peers cannot touch the host's computer. These are refused to them, including from inside `script.eval`:
  - `doc.list`, `doc.select`, `doc.new`, `doc.open`, `doc.save`, `doc.export`
  - `view.zoom`, `color.get`, `color.set`
  - `session.host`, `session.join`, `session.leave`
  - `view.screenshot` writing to a path, or of the whole window (remote peers get the canvas as base64, and only while
    the host shows the shared image)
- Images a peer sends are checked as they are read (sizes up to 16384 pixels a side, at most 1000 layers).
- **Traffic is not encrypted.** Use a session only on a network you trust, or over a VPN or SSH tunnel.
