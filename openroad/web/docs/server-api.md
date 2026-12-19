# Web Viewer Server API

This document describes the wire protocol between the OpenROAD web
viewer's browser frontend and its C++ server. The protocol is intended
to be stable enough that an alternate client (custom browser app,
headless test driver, third-party visualization) can be implemented
against it without reading the JavaScript reference frontend.

The server exposes HTTP routes for its embedded assets and a layout
image, and one WebSocket endpoint for all dynamic operations. The
WebSocket carries a small binary framing with JSON or PNG payloads.

## Connecting

- HTTP and WebSocket share one TCP port (default `8080`, configured via
  `web_server -port`). A single Boost.Beast listener serves both.
- HTTP `GET` serves the three assets embedded in the binary: `/` (or
  `/index.html`), `/app.min.js`, and `/THIRD_PARTY_LICENSES.txt`. A query
  string or fragment is ignored. `GET /download/image` renders a PNG of
  the layout from its query parameters. No method other than GET is
  supported. A path with no embedded asset needs the token (see below) and
  answers 401 without one, 404 with it — the gate is deny-by-default, so a
  route added later cannot be left open by accident.
- The assets are stored gzipped. When `Accept-Encoding` allows
  gzip (`gzip`, `x-gzip` or `*`, not at `q=0`; an explicit `gzip` entry
  wins over `*`), the stored bytes go out with `Content-Encoding: gzip`;
  otherwise the server inflates them first. Every asset response carries
  `Vary: Accept-Encoding` and `Cache-Control: no-store`.
- Each session mints an access token and prints the url carrying it
  (`http://<host>:<port>/?token=<hex>`) to stdout; the logger gets it
  redacted. `web_server -token <hex>` supplies the token instead, and then it
  is not printed at all. Pass it as the `token` query
  parameter on the WebSocket upgrade, on `GET /` and on
  `GET /download/image`; without it those are answered with 401. Every
  401 carries `WWW-Authenticate: OpenROAD-Token`, by which the viewer tells
  the server's refusal from a proxy's. The other assets are not gated. A new
  `web_server` mints a new token.
- The session also mints a single-use `ticket`, used only to launch the
  browser without the token on a command line. `GET /?ticket=<hex>` answers
  `302` with `Location: /?token=<hex>` (other query parameters are carried
  over) and the ticket is spent; a second use, one after five minutes, or one
  after the launch it was minted for failed or was skipped, gets 401. A
  second use also logs `WEB-0129` and says so in the 401's body. A
  ticket is not accepted on the WebSocket or on the image download. An
  alternate client has no reason to use one — it has the token. Because it
  is handed over on the browser's command line, a ticket is readable by
  other users of that machine until it is redeemed.
- `GET /download/image` answers 404 when no design is loaded, 400 for a
  malformed `bbox` (not four integers, empty, or wider than an int), and 500
  when the render fails.
- Every HTTP response, refusals included, carries `X-Frame-Options: DENY`,
  `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer` and this
  `Content-Security-Policy`:
  `default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline';
  img-src 'self' data: blob:; connect-src 'self' ws://HOST wss://HOST data:;
  font-src 'self' data:; object-src 'none'; base-uri 'none';
  form-action 'none'; frame-ancestors 'none'`, where `HOST` is the request's
  `Host` header. The page runs no inline script and no `eval`, and loads
  images only from itself, `data:` and `blob:`; another site cannot frame it.
  `ws://HOST wss://HOST` are there because browsers older than CSP Level 3
  (Safari before 15.4, say) do not let `'self'` match a WebSocket; a `Host`
  a CSP source cannot spell, such as an IPv6 literal, leaves them out.
- An HTTP connection whose request has not fully arrived 30 s after it
  opened, or after the previous response on a keep-alive connection, is
  closed, and so is one that takes none of its response for 60 s. A
  WebSocket has Boost.Beast's limits instead: 30 s for the handshake, and a
  close after 300 s with nothing received, with a ping halfway. At most 128
  connections, WebSockets included, are open at once; past that a new one is
  closed as soon as it is accepted, and the first such refusal logs
  `WEB-0138`. The cap keeps the process from running out of file
  descriptors, but it also counts connections that have not shown the token
  yet: a local client without it can still take every place and keep the
  viewer out for as long as it keeps at it.
- The WebSocket upgrade is also at the root path. Once upgraded, all
  request/response traffic uses the binary framing below.

## 3D Interconnect Data

`get_3d_data` returns `chiplets`, `bumps`, and `nets` arrays. Coordinates are
in the database's DBU, in the root chip's coordinate system. Chiplet entries
contain `name` (the hierarchical occurrence path), `x`, `y`, `z`, `width`,
`height`, and `thickness`.

Each `bumps` entry is the compact array
`[chiplet_index, xmin, ymin, xmax, ymax, surface_z]`. The index references
`chiplets`. The XY footprint is the placed bump instance's bounding box,
transformed through the complete chip-instance hierarchy. Z is the owning
region's surface, including face-down orientation. Unplaced bumps are omitted.
Footprints do not imply a bump height or an exact pin polygon.

Each `nets` entry contains `name` (a hierarchical net occurrence path) and
`bumps` (distinct indices into the response's `bumps` array). Nets with fewer
than two displayed terminals are omitted. These are logical `dbChipNet`
memberships, not routed wire segments. The frontend draws first-terminal
flight lines to the remaining terminals, with no physical routing claim.
Repeated chip masters retain separate occurrence indices and connectivity.

The viewer offers independent Bumps, Net links, and Chip bodies controls.
Bump footprints and link endpoints follow the same visual stacking offsets
as their owning chips; True Z removes those offsets. No TSV shapes are
inferred from the chip-level TSV flag: ODB does not expose dedicated TSV
geometry here. Designs without chip data instead return an `info` message.

## Wire frame format

The two directions are not symmetric. A **request** is a plain UTF-8 JSON
document sent as-is (the reference frontend uses `JSON.stringify`); it carries
no header. A **response**, and every server push, is a binary frame with the
following layout:

| Bytes | Field    | Type                | Description                           |
| ----- | -------- | ------------------- | ------------------------------------- |
| 0..3  | `id`     | `uint32` big-endian | Request correlator (see *Correlation*). |
| 4     | `type`   | `uint8`             | Payload type: `0=JSON`, `1=PNG`, `2=Error`, `3=Empty`. |
| 5..7  | reserved | `uint8 × 3`         | Must be zero.                         |
| 8..   | `payload`| bytes               | UTF-8 JSON, PNG-encoded image, or UTF-8 error string. |

### Correlation

- The client picks a 32-bit `id` for each request and the server echoes
  it on the corresponding response. The reference frontend uses a
  monotonically-increasing counter; any unique value is fine.
- Server-push messages (broadcasts that aren't replies to a specific
  request) use `id = 0`.

### Payload types

- `0 = JSON` — body is a UTF-8 JSON document. Default response shape.
- `1 = PNG` — body is a raw PNG file. Used by `tile` and `heatmap_tile`.
- `2 = Error` — body is a UTF-8 plain-text error message. Surfaces in
  the server log as `WEB-0043` (see *Error contract* below).
- `3 = Empty` — the tile is blank: the renderer drew nothing in it. The
  body is zero-length. Returned by `tile`, `overlay_tile` and
  `heatmap_tile` in place of a fully transparent PNG, which would still
  cost the client a decode and a full-size bitmap. Most tiles in a
  viewport are this: every layer with no geometry where the user is
  looking. A client must treat it as "draw nothing here" and, on a
  refresh, must release any image the tile was previously holding.

## Request envelope

Every request from the client is a JSON object with at least:

| Field  | Type     | Required | Description                                 |
| ------ | -------- | :------: | ------------------------------------------- |
| `id`   | `int`    |    ✓     | Request id; echoed back unmodified.         |
| `type` | `string` |    ✓     | Selects the handler. See per-type sections. |

The rest of the object's fields are handler-specific.

A request with malformed JSON, a non-object root, or missing/wrongly-typed
`id` or `type` produces a kError response of the form
`Malformed request (missing or invalid id/type)` and a `WEB-0043`
warning. A well-formed request whose `type` is not registered produces
`Unknown request type: <type>` and the same warning.

## Wire conventions

The server is **strict on field types**. Every field below has one
canonical JSON type; sending any other type for a present field yields a
`kError` response.

- Integers travel as JSON numbers parsed as `int64`.
- Booleans travel as JSON `true` / `false`.
- Doubles are JSON numbers; whole-valued numbers may parse as integers
  on the wire, which the server tolerates for double-typed fields only.
- Strings are JSON strings; arrays are JSON arrays.
- Two narrow exceptions documented inline:
  - `select.zoom` accepts `int` or `double` (Leaflet's `zoomSnap: 0`
    permits fractional zoom values).
  - `set_heatmap.value` for `int`-typed settings accepts `int` or
    `double` and rounds (the JS frontend always uses `parseFloat`).

A "✓" in the **Required** column means the server reads the field
unconditionally. Missing fields throw and produce a `kError`.

---

## Server-push messages

These arrive with `id = 0` and `type = JSON`. The client subscribes by
simply listening on the WebSocket; there's no opt-in.

| `type` field   | Trigger                                                                 | Body                            |
| -------------- | ----------------------------------------------------------------------- | ------------------------------- |
| `refresh`      | Initial spatial-index build finished after a connection / `web_server`. | `{"type":"refresh"}`            |
| `log`          | Buffered server log lines being flushed to clients.                     | `{"type":"log","text":"<lines>"}` |
| `debug_paused` | The graphics-debug pause hook entered (e.g. placer breakpoint).         | `{"type":"debug_paused"}`       |
| `debug_resumed`| Pause hook exited.                                                      | `{"type":"debug_resumed"}`      |
| `debug_refresh`| Debug overlay needs a re-render.                                        | `{"type":"debug_refresh"}`      |
| `shutdown`     | Server is exiting; client should not auto-reconnect.                    | `{"type":"shutdown"}`           |

---

## Tile rendering

### Tile sizing

`tile`, `overlay_tile` and `heatmap_tile` all accept the same two optional
sizing fields, and a client that draws them on top of one another must send
the same values to all three — a highlight rendered at a different pixel
count is rescaled by the browser and no longer sits on the shape it
highlights.

| Field     | Type    | Default | Description |
| --------- | ------- | :-----: | ----------- |
| `dpr`     | `float` |   `1`   | The display's device pixel ratio. Clamped to `[1, 3]` and rounded to two decimals; the server and `tile-request.js` must quantize identically. |
| `tile_px` | `int`   |    —    | The exact device-pixel side the client will display the tile in. Clamped to `[32, 2048]`. Absent or unusable means "not specified", and the server renders `256 × dpr`. |

Sent explicitly rather than derived from `dpr`, because a tile's CSS box is
only a whole number of device pixels when `tileSize × dpr` is an integer.

### `tile`

Render a single 256×256 PNG tile of the layout.

| Field            | Type     | Required | Description |
| ---------------- | -------- | :------: | ----------- |
| `layer`          | `string` |    ✓     | Layer name (`metal1`, `metal2`, …) or one of the synthetic layers `_instances`, `_modules`, `_clusters`, `_pins`, or `_overlay`. |
| `z`              | `int`    |    ✓     | Leaflet tile zoom level (0 = whole design). |
| `x`              | `int`    |    ✓     | Tile column at zoom `z`. |
| `y`              | `int`    |    ✓     | Tile row at zoom `z`. |
| `visible_layers` | `string[]` | ✓ | Tech layers currently visible, the union over the dies; an empty array hides them all. Read only by `_pins` and by the overlays whose `layers_by` group is on (see `tech`); every other tile ignores it, and it is left out of their cache key. |
| `chiplet`        | `string` |    —     | Chiplet path (as in the `tech` response's `chiplets[].path`) of the die a tech-layer tile draws. Two dies can share a layer name; omitted draws every visible chiplet. |
| `chiplet_hidden_layers` | `object` | — | `{ "<chiplet path>": ["<layer>", …] }`: layers hidden on that die only, while `visible_layers` still lists them. Read by the same tiles as `visible_layers`; a tech-layer tile names its die with `chiplet` instead. |
| *visibility flags* | `bool` |  per-flag default | See *TileVisibility flags* below. Any flag may be omitted to take the default. |
| `site_<name>`    | `bool`   |    —     | Per-row-site visibility. Only consulted when `rows == true`. |

**Response:** PNG image (frame type `1`), or frame type `3` with no body
when the layer has nothing to draw in this tile.

### `overlay_tile`

Render one tile of the highlight overlay — selection, hover, timing paths,
DRC markers, route guides, flight lines and user labels — on a transparent
background, on the same tile grid as `tile`. Kept separate from the layer
tiles so a selection change repaints one pane instead of re-rendering every
layer's geometry.

| Field                 | Type       | Required | Description |
| --------------------- | ---------- | :------: | ----------- |
| `z`                   | `int`      |    ✓     | Leaflet tile zoom level, as for `tile`. |
| `x`                   | `int`      |    ✓     | Tile column at zoom `z`. |
| `y`                   | `int`      |    ✓     | Tile row at zoom `z`. |
| `visible_layers`      | `string[]` |    —     | Tech layers currently visible. Consulted so route guides respect layer visibility; omitted means draw guides on every layer. |
| `highlight_selected`  | `bool`     |    —     | Default `true`. Draws the current selection's rects, polygons *and* flywires. Turning it off draws none of the three; hover and the timing shapes are separate states and are unaffected. |
| `flywires_only`       | `bool`     |    —     | Default `false`. Reduce a selection's highlight to its flight lines. Latched in the session: flipping it re-derives the highlights in place, so the change takes effect without re-selecting — but never resurrects highlights an explicit clear removed. |
| `focused_nets_guides` | `bool`     |    —     | Default `false`. Draw route guides for the focused nets. |
| `draw_labels`         | `bool`     |    —     | Default `true`. Draw user labels (`add_label`). |
| `debug_renderers`     | `bool`     |    —     | Default `false`. Debug renderers are active, so the highlight must be re-derived every frame to track instances that move between them. |

**Response:** PNG image (frame type `1`), or frame type `3` with no body
when nothing is highlighted in this tile — which is the usual case, since
the overlay holds nothing at all until something is selected.

The `_modules` and `_clusters` layers color each instance by its `dbModule` /
`dbGroup`, and each draws only while its own flag (`module_view` /
`cluster_view`) is true and the session holds a color map (`set_module_colors` /
`set_group_colors`); otherwise the tile comes back fully transparent.  Clients
should therefore keep both layers mounted and toggle the flag, not the layer:
making the map's layer set a second record of the flag is what let the viewer's
hierarchy coloring checkbox get stuck until a page reload.  The viewer drives
both flags from one "Hierarchy view" checkbox and the Hierarchy tab's active
source, so at most one of them is ever true there; a Tcl or test client is free
to set both.

### `bounds`

Return the design's bounding box and shape-cache readiness.

No request fields beyond the envelope.

**Response (JSON):**
```json
{
  "bounds": [[yMin, xMin], [yMax, xMax]],
  "shapes_ready": true,
  "pin_max_size": 200
}
```

`bounds` is in DBU. `shapes_ready` indicates whether the spatial index
finished building (the `refresh` push fires when this flips to true).
`pin_max_size` is the largest BPin dimension in DBU, used by the client
to size the pin-marker overlay.

### `layer_extents`

Return where each tech layer's `tile`s can have content, so the client
can skip requesting tiles that would come back empty.

No request fields beyond the envelope.

**Response (JSON):**
```json
{
  "supported": true,
  "layers": {
    "metal1": [x0, y0, x1, y1],
    "metal9": null
  },
  "gated": {
    "inst_pins": {"metal1": [x0, y0, x1, y1]},
    "blockages": {"metal1": [x0, y0, x1, y1]},
    "routing_obstructions": {},
    "fills": {}
  }
}
```

Each rect is a conservative bounding box, as fractions of the zoom-0 tile
with `y` running down, so tile `(z, x, y)` covers `[x, x+1] × [y, y+1] / 2^z`.
`layers` holds each tech layer's routing, special-net and BTerm shapes
(`null`: none anywhere). `gated` holds, per `tile` visibility flag, the
extent of what that flag alone draws on each layer it reaches — master pins,
master obstructions, routing obstructions and fills; a layer that source
does not reach is absent. A tile can be skipped when it misses the layer's
`layers` rect and every `gated` rect whose flag is not off. A layer missing
from `layers` (the `_`-prefixed pseudo layers) must always be requested,
unless it is in `sized` below.
Only design geometry is covered: tracks and the debug overlays also draw on
layer tiles, so tiles are requested regardless while those are on.
`supported` is false when no chiplet has geometry, and the client then
requests every tile.

A multi-chiplet design leaves `layers` and `gated` empty and describes each
die under `chiplets`, keyed by chiplet path, for the tiles a `chiplet` scopes
to that die:
```json
"chiplets": {
  "top/die0": {
    "outline": [[x0, y0, x1, y1], …],
    "layers": {"metal1": [x0, y0, x1, y1]},
    "gated": {"inst_pins": {"metal1": [x0, y0, x1, y1]}, …}
  }
}
```
`outline` holds one box per edge of the die outline, which every layer tile of
a die draws; such a tile can be skipped when it misses every edge as well as
the die's `layers` and `gated` rects. A die or a layer it does not list must
always be requested.

A layer in `sized` draws only on features long enough on screen — the
instance and pin names of `_inst_labels` need an instance at least
`min_css_px` CSS pixels at its longest side:
```json
"sized": {
  "_inst_labels": {
    "min_css_px": 14,
    "by_size": [[0.0001, [x0, y0, x1, y1]], [0.0002, [x0, y0, x1, y1]],
                [0.0004, null]]
  }
}
```
Each `by_size` entry is a size, as a fraction of the zoom-0 tile, and the
extent of every feature at least that large, in ascending size; the last is
past the largest feature and `null`. At zoom `z` on tiles `T` CSS pixels wide
a feature needs `min_css_px / (T · 2^z)`; the tile can be skipped when it
misses the extent of the last entry no larger than that (or of the first).

The extents describe the design when the request was served; after a
`refresh` push they must be discarded and fetched again.

### `tech`

Return tech-layer metadata, sites, and block info.

No request fields.

**Response (JSON):**
```json
{
  "layers": ["metal1", "via1", "metal2", "..."],
  "layer_colors": [[r, g, b], ...],
  "sites": ["FreePDK45_38x28_10R_NP_162NW_34O", "..."],
  "has_liberty": true,
  "overlays": [
    {"name": "_inst_labels", "z_index": 999,
     "shown_by": [["inst_names"], ["inst_pins", "inst_pin_names"]],
     "layers_by": [["inst_pins", "inst_pin_names"]]}
  ],
  "dbu_per_micron": 1000,
  "block_name": "top"
}
```

`layer_colors` is parallel to `layers`; each entry is RGB in `0..255`.
`block_name` is the empty string when no block is loaded.

`overlays` lists the self-painting pseudo layers this design can draw (an
overlay with nothing to draw, such as `_regions` in a design without regions,
is left out), each a `tile` layer of its own: `z_index` is its pane order
against the tech layers (`3` upwards), `_instances` (`0`) and `_pins` (`1`).
`shown_by` and `layers_by` are groups of `tile` visibility keys, on when every
key of any one group is on: the overlay draws anything when `shown_by` is on,
and what it draws depends on `visible_layers` when `layers_by` is on (an
empty group always is), so its tiles must be fetched again when those change.

---

## Selection and inspection

### `select`

Pick the topmost selectable object at a DBU coordinate. Cycles through
overlapping objects on repeated calls at the same point.

| Field            | Type     | Required | Description |
| ---------------- | -------- | :------: | ----------- |
| `dbu_x`          | `int`    |    ✓     | X coordinate in DBU. |
| `dbu_y`          | `int`    |    ✓     | Y coordinate in DBU. |
| `zoom`           | `int` or `double` | ✓ | Current Leaflet zoom level. Server truncates fractional values. |
| `visible_layers` | `string[]`|    ✓    | Same semantics as `tile`. |
| `chiplet_hidden_layers` | `object` | — | Same as `tile`: a layer hidden on one die is not picked there. |
| `chiplet_nonselectable_layers` | `object` | — | `{ "<chiplet path>": ["<layer>", …] }`: layers made unselectable on that die only, while `selectable_layers` still lists them. |
| *visibility flags* | `bool` |  per-flag default | Same as `tile`. |
| `site_<name>`    | `bool`   |    —     | Same as `tile`. |

**Response (JSON):** the inspect payload (see `inspect` below) plus a
top-level `selected` array listing every overlapping candidate:

```json
{
  "selected": [
    {"name": "buf1", "type": "Inst", "bbox": [xMin, yMin, xMax, yMax]},
    ...
  ],
  "can_navigate_back": 0,
  "name": "buf1",
  "type": "Inst",
  "properties": [...],
  "bbox": [xMin, yMin, xMax, yMax]
}
```

When no object is selectable at the point, `selected` is `[]` and only
`can_navigate_back` is set (no `name`/`type`/`properties`).

### `inspect`

Re-inspect a previously-selected object using its session-local id from
a prior `select`.

| Field       | Type  | Required | Description                                            |
| ----------- | ----- | :------: | ------------------------------------------------------ |
| `select_id` | `int` |    ✓     | ID returned in a previous `select` `*_select_id` field. |

**Response (JSON):** same shape as the inspect portion of `select`'s
response, *without* the `selected` array:

```json
{
  "can_navigate_back": 1,
  "name": "buf1/Z",
  "type": "ITerm",
  "properties": [
    {"name": "Master", "value": "BUF_X16",
     "value_select_id": 12},
    {"name": "Children", "children": [
      {"name": "child", "value": "...", "value_select_id": 13},
      ...
    ]}
  ],
  "bbox": [xMin, yMin, xMax, yMax],
  "has_guides": 1
}
```

`*_select_id` fields appear next to any property whose value is itself
selectable; the client passes them back via `inspect` to drill down.
`has_guides` is present (and `1`) only when the inspected object is a
net with route guides. `can_navigate_back` is `1` whenever the
back-navigation history is non-empty.

If `select_id` is out of range, the response includes
`{"error": "invalid select_id"}` instead of the metadata.

### `inspect_back`

Pop the back-navigation stack and re-emit the inspect payload for the
previous object. No request fields.

**Response (JSON):** same shape as `inspect` but for the previous object.

### `hover`

Highlight an object's shapes (mouseover preview) without selecting it.

| Field       | Type  | Required | Description                                                |
| ----------- | ----- | :------: | ---------------------------------------------------------- |
| `select_id` | `int` |    ✓     | Selectable id; pass `-1` to clear hover (mouseleave).      |

**Response (JSON):**
```json
{"ok": 1, "count": 3, "rects": [[xMin, yMin, xMax, yMax], ...]}
```

`count` is the number of highlight rects collected; an empty rect array
falls back to the object bbox.

### `snap`

Find the nearest design edge to a cursor position (for the ruler /
crosshair tool).

| Field             | Type        | Required | Description |
| ----------------- | ----------- | :------: | ----------- |
| `dbu_x`           | `int`       |    ✓     | Cursor X in DBU. |
| `dbu_y`           | `int`       |    ✓     | Cursor Y in DBU. |
| `radius`          | `int`       |    ✓     | Search radius in DBU. |
| `point_threshold` | `int`       |    ✓     | If two snap candidates fall within this many DBU of each other, prefer the point endpoint. |
| `horizontal`      | `bool`      |    ✓     | Allow snapping to horizontal edges. |
| `vertical`        | `bool`      |    ✓     | Allow snapping to vertical edges. |
| `visible_layers`  | `string[]`  |    ✓     | Layers to consider for routing snaps. |
| *visibility flags*| `bool`      |  per-flag default | Same as `tile`. |

**Response (JSON):**
```json
{
  "found": true,
  "is_point": false,
  "edge": [[x1, y1], [x2, y2]]
}
```

`is_point` is `true` when the snap collapsed to a point (e.g. corner).
On `"found": false`, `edge` and `is_point` are absent.

---

## Schematic

### `schematic_cone`

Build a cone of influence around an instance (fanin/fanout) and return
it as a Yosys-format netlist for the netlistsvg renderer.

For 3DBlox designs, instance names use the chip-instance prefix, for example
`die0/buf1`. The chip instance's full path from the root, as layout selection
reports it (for example `top/die0/buf1`), is accepted too. Returned cell, port,
and net names use the short prefix to keep objects on different dies distinct.
`schematic_path` and `schematic_inspect` accept these qualified instance names
as well.

| Field           | Type     | Required | Description                                |
| --------------- | -------- | :------: | ------------------------------------------ |
| `inst_name`     | `string` |    ✓     | Anchor instance name.                      |
| `fanin_depth`   | `int`    |    ✓     | BFS depth upstream (`0` = no fanin).        |
| `fanout_depth`  | `int`    |    ✓     | BFS depth downstream.                       |

**Response (JSON):** a Yosys netlist JSON
([schema](https://yosyshq.readthedocs.io/projects/yosys/en/latest/cmd/write_json.html))
limited to one module named `top`:

```json
{
  "modules": {
    "top": {
      "attributes": {},
      "ports":    {"<bterm name>": {"direction": "input", "bits": [n]}},
      "cells":    {"<inst name>":  {"hide_name": 0, "type": "<master>", "attributes": {}, "parameters": {}, "port_directions": {...}, "connections": {...}}},
      "netnames": {"<net name>":   {"hide_name": 0, "bits": [n], "attributes": {}}}
    }
  }
}
```

Cones are capped at 150 instances; nets with fanout > 30 are skipped to
keep the schematic readable.

#### Gate symbol hints

Cells recognized from their Liberty function carry three extra fields
beyond the Yosys schema. They are rendering *hints* only — `type` stays
the real master name, and a client that ignores them still gets a
correct netlist, just drawn as generic boxes.

| Field         | Type     | Description                                          |
| ------------- | -------- | ---------------------------------------------------- |
| `gate_kind`   | `string` | `and`/`nand`/`or`/`nor`/`xor`/`xnor`/`not`/`buf` for simple gates, `aoi`/`oai` for compound and/or-invert gates, `dff`/`dffr`/`dffs` for D-flip flops. Absent when the cell is not recognized. |
| `gate_ports`  | `object` | Register symbol port id → real Liberty pin name (e.g. `{"CK": "CK", "Q": "Q"}`), letting the viewer route the skin symbol while still labeling the design's own pin names. |
| `gate_terms`  | `array`  | `aoi`/`oai` only: the input pin names of each first-level term (AOI21 → `[["A"], ["B1", "B2"]]`). A one-pin term feeds the second-level gate directly. The viewer derives the symbol port ids from this grouping, so no `gate_ports` is sent. |

### `schematic_full`

Same shape as `schematic_cone` but emits the entire block (no caps). No
request fields.

### `schematic_path`

Build a schematic from an explicit list of instances — used to draw the
cells of one timing path, as listed in the timing panel's detail table.

| Field        | Type       | Required | Description                              |
| ------------ | ---------- | :------: | ---------------------------------------- |
| `inst_names` | `string[]` |    ✓     | Instance names to include. |

Names that match no instance are skipped rather than erroring, so callers
may pass pin-derived names that include block ports. Capped at 400
instances. Only nets touching a listed instance are wired; every other
pin renders as a short dangling stub.

**Response (JSON):** same Yosys netlist shape as `schematic_cone`.

### `schematic_inspect`

Inspect a single instance by name (used when the schematic widget
selects a cell). Equivalent to a `select`+`inspect` pair but skips the
geometric pick.

| Field       | Type     | Required | Description                  |
| ----------- | -------- | :------: | ---------------------------- |
| `inst_name` | `string` |    ✓     | Instance name to inspect.    |

**Response (JSON):** same shape as `inspect`.

---

## Tcl

### `tcl_eval`

Evaluate a Tcl command. Captures `info` log output and the command's
result.

| Field | Type     | Required | Description           |
| ----- | -------- | :------: | --------------------- |
| `cmd` | `string` |    ✓     | The Tcl source string. |

**Response (JSON):**
```json
{
  "output":  "captured stdout/log lines",
  "result":  "Tcl_GetStringResult(interp)",
  "is_error": false
}
```

When the user runs `exit` or `quit` from the browser, the server's
override turns the result into a shutdown signal:

```json
{
  "output":   "...",
  "result":   "Exiting OpenROAD.",
  "is_error": false,
  "action":   "shutdown"
}
```

Clients that see `action: "shutdown"` should disable auto-reconnect.

### `tcl_complete`

Tab-completion for the Tcl prompt. Splits the line at the cursor and
reports candidate completions plus the replacement range.

| Field        | Type     | Required | Description                              |
| ------------ | -------- | :------: | ---------------------------------------- |
| `line`       | `string` |    ✓     | Full input line.                         |
| `cursor_pos` | `int`    |    ✓     | Cursor offset into `line` (0-based).     |

**Response (JSON):**
```json
{
  "completions":   ["...", "..."],
  "mode":          "commands" | "variables" | "arguments",
  "prefix":        "the matched prefix",
  "replace_start": 4,
  "replace_end":   8
}
```

---

## Timing and charts

### `timing_report`

Return the worst N timing paths.

| Field           | Type       | Required | Default    | Description                                                                                                                                                     |
| --------------- | ---------- | :------: | ---------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `is_setup`      | `bool`     |    ✓     | —          | `true` → setup paths, `false` → hold.                                                                                                                           |
| `max_paths`     | `int`      |    ✓     | —          | Maximum number of paths to return, 0 to 10000. See below.                                                                                                       |
| `slack_min`     | `double`   |          | `-FLT_MAX` | Lower edge (inclusive) of a slack histogram bar. See below.                                                                                                     |
| `slack_max`     | `double`   |          | `+FLT_MAX` | Upper edge (exclusive) of a slack histogram bar. See below.                                                                                                     |
| `unconstrained` | `bool`     |          | `false`    | Include paths with no timing constraint. Only in the per-group report.                                                                                          |
| `path_groups`   | `string[]` |          | `[]`       | The slack histogram's path groups. See below.                                                                                                                   |
| `clock_name`    | `string`   |          | `""`       | The slack histogram's clock: without `path_groups`, its path group; with them, the paths it captures in those groups. A name that is no clock returns no paths. |

With none of `slack_min`, `slack_max`, `path_groups`, and `clock_name`, the
report lists the worst `max_paths` paths of each path group, at most 10000
in all. With any of them, it lists the endpoints a `slack_histogram` with
the same `path_groups` and `clock_name` counts in `[slack_min, slack_max)`,
the bar a client drills into: the worst path of each, by slack, `max_paths`
at most. Those endpoints have a finite slack, so `unconstrained` does not
apply.

A design with no SDC constraints has no constrained path ends, so
`unconstrained: false` returns an empty `paths` array. This mirrors the
Qt GUI's "Unconstrained" checkbox in `TimingControlsDialog`.

**Response (JSON):**
```json
{
  "paths": [
    {
      "start_clk": "clk",  "end_clk": "clk",
      "required":  1.0,    "arrival": 1.5,
      "slack":    -0.5,    "skew":    0.0,
      "path_delay": 0.9,   "logic_depth": 4, "fanout": 12,
      "start_pin":  "ff1/CK", "end_pin": "ff2/D",
      "data_nodes":    [{"pin": "...", "inst": "...", "fanout": 1, "rise": true,  "clk": false, "time": 0.0, "delay": 0.0, "slew": 0.0, "load": 0.0}, ...],
      "capture_nodes": [{...}]
    },
    ...
  ]
}
```

`inst` is the instance owning `pin`, empty for block ports. It lets
clients join a path onto instance-keyed views without splitting `pin` on
the hierarchy delimiter, which is ambiguous when instance names contain
it.

### `timing_highlight`

Highlight one timing path's shapes on the layout, optionally with a
single stage emphasized.

| Field        | Type     | Required when            | Description                                                    |
| ------------ | -------- | ------------------------ | -------------------------------------------------------------- |
| `path_index` | `int`    | always                   | `-1` clears; any other value highlights the path the fields below identify. A saved report, which has no server, picks its pre-rendered overlay by this index. |
| `is_setup`   | `bool`   | `path_index >= 0`        | Which side of the report holds the path: setup or hold.        |
| `start_pin`  | `string` | `path_index >= 0`        | `start_pin` of the selected path.                              |
| `end_pin`    | `string` | `path_index >= 0`        | `end_pin` of the selected path.                                |
| `start_clk`  | `string` | `path_index >= 0`        | `start_clk` of the selected path.                              |
| `end_clk`    | `string` | `path_index >= 0`        | `end_clk` of the selected path.                                |
| `unconstrained` | `bool` | optional, `>= 0` only   | Include unconstrained paths in the re-run report.              |
| `max_paths`  | `int`    | optional, `>= 0` only    | Report path limit. Defaults to `100`.                         |
| `slack_min`  | `double` | optional, `>= 0` only    | Report lower slack bound. Defaults to `-FLT_MAX`.             |
| `slack_max`  | `double` | optional, `>= 0` only    | Report upper slack bound. Defaults to `+FLT_MAX`.             |
| `path_groups` | `string[]` | optional, `>= 0` only | Report path groups, as in `timing_report`. Defaults to every group. |
| `clock_name` | `string` | optional, `>= 0` only    | Report capturing clock, as in `timing_report`. Defaults to every clock. |
| `pin_name`   | `string` | optional, `>= 0` only    | If set, emphasize this pin's net within the path.              |

The server re-runs the report with `unconstrained`, `max_paths`,
`slack_min`, `slack_max`, `path_groups`, and `clock_name`, then picks the
path whose pins and clocks all match: a register two clocks capture has a
path per clock with the same pins. If the options differ from the
`timing_report` the row came from, the worst case is no highlight rather
than a different path.

**Response (JSON):** `{"ok": true}`. The actual update is the layer
overlay redraw on the next `tile` request.

### `slack_histogram`

Histogram of endpoint slacks for one side of the timing report.

| Field         | Type       | Required | Description                                                                                                                                             |
| ------------- | ---------- | :------: | ------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `is_setup`    | `bool`     |    ✓     | Setup vs hold endpoints.                                                                                                                                |
| `path_group`  | `string`   |          | If non-empty, restrict to this path group. Default: all.                                                                                                |
| `path_groups` | `string[]` |          | If non-empty, one stacked `series` per group; `bins` count their union. Takes precedence over `path_group`.                                             |
| `clock_name`  | `string`   |          | If non-empty, restrict to the endpoints this clock captures, in its own path group when no group is given. A name that is no clock counts no endpoints. |

Each endpoint counts once, in the bin `[lower, upper)` that holds its worst
slack; with several `path_groups`, in the group where that slack is (ties go
to the earlier group). A `timing_report` with a bin's `lower` and
`upper` as `slack_min` and `slack_max`, and the same `path_groups` and
`clock_name`, lists that bin's endpoints.

**Response (JSON):**
```json
{
  "bins": [{"lower": -1.0, "upper": 0.0, "count": 12, "negative": true}, ...],
  "unconstrained_count": 5,
  "total_endpoints":    1234,
  "time_unit":          "ns",
  "clocks": [{"name": "clk", "period": 1.0}],
  "series": [{"name": "reg2reg", "counts": [7, ...]}, ...]
}
```

`series` is present only when `path_groups` has more than one group; each
entry's `counts` parallels `bins`, and the `counts` of a bin sum to its
`bins[i].count`.

### `chart_filters`

List the path groups and clocks available for the slack histogram
filter dropdowns. No request fields.

**Response (JSON):**
```json
{"path_groups": ["**default**", ...], "clocks": ["clk1", "clk2", ...]}
```

### `clock_tree`

Compute the clock tree (CTS view).

No request fields.

**Response (JSON):**
```json
{
  "clocks": [
    {
      "name": "clk",
      "min_arrival": 0.0,
      "max_arrival": 0.5,
      "time_unit":   "ns",
      "nodes": [
        {"id": 0, "parent_id": -1, "name": "...", "pin_name": "...",
         "type": "root" | "buffer" | "inverter" | "clock_gate" | "register" | "macro" | "unknown",
         "arrival": 0.0, "delay": 0.0, "fanout": 0, "level": 0,
         "dbu_x": 0, "dbu_y": 0},
        ...
      ]
    }
  ]
}
```

### `clock_tree_highlight`

Highlight a single clock-tree node's instance in the layout.

| Field       | Type     | Required | Description                              |
| ----------- | -------- | :------: | ---------------------------------------- |
| `inst_name` | `string` |    ✓     | Empty string clears the highlight.        |

**Response (JSON):** `{"ok": true}`.

---

## Module and cluster hierarchy

### `module_hierarchy`

Return the `dbModule` tree (Verilog Modules view of the Hierarchy panel).

No request fields.

**Response (JSON):**
```json
{
  "nodes": [
    {
      "id": 0, "parent_id": -1,
      "inst_name":   "<top>", "module_name": "...",
      "insts":     1234, "macros":      0, "modules":     5,
      "area":     1.23,
      "local_insts": 100, "local_macros": 0, "local_modules": 5,
      "node_kind":   1,           // present when not kModule (kLeafGroup=1, kTypeGroup=2, kInstance=3)
      "odb_id":      42,           // present only on kModule nodes
      "color":       [r, g, b]     // present only on kModule nodes
    },
    ...
  ]
}
```

### `set_module_colors`

Update the per-module color override map (for the `_modules` tile
layer).

| Field    | Type     | Required | Description                                                                                  |
| -------- | -------- | :------: | -------------------------------------------------------------------------------------------- |
| `colors` | `string` |    ✓     | Custom delimited form: `<id>:<r>,<g>,<b>,<a>;<id>:<r>,<g>,<b>,<a>;...`. Empty = clear all. |

**Response (JSON):** `{"ok": 1, "count": <updated module count>}`.

### `group_hierarchy`

Return the `dbGroup` tree (Instance Groups view of the Hierarchy panel).  Every group in the block
is reported, whatever created it — power/voltage domains, regions, or the
nested `VISUAL_DEBUG` clustering `rtl_macro_placer -keep_clustering_data`
writes — distinguished by `type`.  Nodes are in DFS order, so a parent always
precedes its children.

No request fields.

**Response (JSON):**
```json
{
  "nodes": [
    {
      "id": 0, "parent_id": -1,
      "name":  "root", "type": "VISUAL_DEBUG",
      "odb_id": 42,
      "insts": 1234, "macros": 2, "groups": 7,   // hierarchical
      "area":  1.23,                              // μm², hierarchical
      "local_insts": 100, "local_macros": 0, "local_groups": 3,
      "bbox":  [xMin, yMin, xMax, yMax],          // members, recursive; zeros when empty
      "color": [r, g, b]
    },
    ...
  ]
}
```

### `set_group_colors`

Update the per-cluster color override map (for the `_clusters` tile layer).
Same payload shape as `set_module_colors`, keyed by `dbGroup` id.

| Field    | Type     | Required | Description                                                                                  |
| -------- | -------- | :------: | -------------------------------------------------------------------------------------------- |
| `colors` | `string` |    ✓     | Custom delimited form: `<id>:<r>,<g>,<b>,<a>;<id>:<r>,<g>,<b>,<a>;...`. Empty = clear all. |

**Response (JSON):** `{"ok": 1, "count": <updated cluster count>}`.

### `find`

Select every object of one type whose name matches a pattern — the
counterpart of the Qt GUI's Find dialog.  The matches are added to the
selection rather than replacing it, as in the Qt GUI.

| Field        | Type     | Required | Description                                                  |
| ------------ | -------- | :------: | ------------------------------------------------------------ |
| `obj_type`   | `string` |    ✓     | `inst`, `net` or `port`. Note it is *not* `type`, which the envelope uses. |
| `pattern`    | `string` |    ✓     | Unix glob (`*`, `?`, `[...]`); a plain name matches only itself. |
| `match_case` | `bool`   |    —     | Default `false`.                                              |
| `use_dbu`    | `bool`   |    —     | Same as `inspect`.                                            |

**Response (JSON):** `count` (every match) and `truncated` (`true` when more
than 1000 matched; only the first 1000 are selected), `selection_count`,
`sel_has_inst` and `sel_has_net`.  When something matched it also carries the
inspect payload of the first match and `selection_index`.  Errors on an unknown
`obj_type`.

### `clear_highlights`

Drop the members of the colored highlight groups.  The selection is separate
state and is left alone.

| Field   | Type  | Required | Description                                                     |
| ------- | ----- | :------: | --------------------------------------------------------------- |
| `group` | `int` |    —     | `0..15` to clear just that group; `-1` (default) clears them all. |

**Response (JSON):** `{"ok": 1, "cleared": <members removed>}`.

### `set_focus_nets`

Add or remove a net from the focus-nets set (route-tracing overlay).

| Field      | Type     | Required | Description                                            |
| ---------- | -------- | :------: | ------------------------------------------------------ |
| `action`   | `string` |    ✓     | `"add"`, `"remove"`, or `"clear"`.                     |
| `net_name` | `string` |    ✓     | Net name for `add`/`remove`. Pass `""` for `clear`; the value is unused but the field must be present. |

**Response (JSON):** `{"ok": 1, "count": <focus-net count>}`.

### `set_route_guides`

Same shape as `set_focus_nets` but updates the route-guides overlay.

---

## Heat maps

### `heatmaps`

Return metadata for every registered heat map.

No request fields.

**Response (JSON):**
```json
{
  "active":  "Pin",                    // empty when none active
  "heatmaps": [
    {
      "name":               "Pin",
      "title":              "Pin Density",
      "active":             true,
      "settings_group":     "Density",
      "has_data":           true,
      "can_adjust_grid":    true,
      "show_numbers":       false,
      "show_legend":        true,
      "supports_numbers":   true,
      "units":              "/um²",
      "display_range_increment": 1.0,
      "display_min":        0.0,    "display_max":       100.0,
      "display_min_limit":  0.0,    "display_max_limit": 100.0,
      "draw_below_min":     true,   "draw_above_max":    true,
      "log_scale":          false,  "reverse_log":       false,
      "grid_x":             10.0,   "grid_y":           10.0,
      "grid_min":           1.0,    "grid_max":         1000.0,
      "alpha":              150,    "alpha_min":        0,    "alpha_max": 255,
      "bounds":             [xMin, yMin, xMax, yMax],
      "options":            [...],   // source-specific extra settings
      "legend":             [{"value": "5.0", "color": [r, g, b, a]}, ...]
    },
    ...
  ]
}
```

### `set_active_heatmap`

Activate a heat map (or none).

| Field   | Type     | Required | Description                            |
| ------- | -------- | :------: | -------------------------------------- |
| `name`  | `string` |    ✓     | Empty string deactivates the current.   |

**Response (JSON):** same shape as `heatmaps`.

### `set_heatmap`

Update one setting on one heat map.

| Field    | Type     | Required | Description |
| -------- | -------- | :------: | ----------- |
| `name`   | `string` |    ✓     | Heat-map name (e.g. `"Pin"`). |
| `option` | `string` |    ✓     | Setting key (e.g. `"DisplayMin"`, `"Alpha"`, `"ShowNumbers"`); also `"rebuild"` to force a re-population. |
| `value`  | `bool`, `int`, `double`, or `string` | ✓ when `option != "rebuild"` | Type must match the setting's variant slot, with one tolerance: int-typed settings accept JSON doubles and round (the JS frontend always uses `parseFloat`). |

**Response (JSON):** same shape as `heatmaps`.

### `heatmap_tile`

Render one tile for the active heat map (or a specified one).

| Field  | Type     | Required | Description                                                |
| ------ | -------- | :------: | ---------------------------------------------------------- |
| `name` | `string` |    ✓     | Heat-map name; empty string ⇒ use the active heat map.     |
| `z`    | `int`    |    ✓     | Tile zoom. |
| `x`    | `int`    |    ✓     | Tile column. |
| `y`    | `int`    |    ✓     | Tile row. |

**Response:** PNG (frame type `1`), or frame type `3` with no body when
the heat map has no populated bin in this tile.

---

## DRC

### `drc_categories`

List top-level DRC categories.

No request fields.

**Response (JSON):**
```json
{
  "categories": [
    {"name": "DRC", "count": 42, "description": "...", "source": "..."},
    ...
  ]
}
```

`description` and `source` are present only when the category provides
them.

### `drc_markers`

Drill into one DRC category and return its subcategories + markers.

| Field              | Type     | Required | Description                                                                       |
| ------------------ | -------- | :------: | --------------------------------------------------------------------------------- |
| `category`         | `string` |    ✓     | Top-level category name. Empty string clears the active category and returns `{"subcategories":[]}`. |
| `reset_visibility` | `bool`   |          | Hide every marker of the category first. The viewer sets it when the user picks a category, and leaves it out when it reloads the active one. Default `false`. |

**Response (JSON):**
```json
{
  "name":        "DRC",
  "total_count": 42,
  "subcategories": [
    {
      "name":  "Subcat",
      "count": 3,
      "subcategories": [...],
      "markers": [
        {
          "id":     1,
          "index":  1,
          "name":   "...",
          "visited": false, "visible": true, "waived": false,
          "bbox":   [xMin, yMin, xMax, yMax],
          "layer":  "metal1",         // optional
          "comment": "rule X",        // optional
          "sources": [{"type": "Net" | "Inst" | "ITerm" | "BTerm" | "Object", "name": "..."}, ...]
        },
        ...
      ]
    },
    ...
  ]
}
```

When the named category isn't found, the response is
`{"error": "Category not found: <name>"}`.

### `drc_load_report`

Load DRC markers from a `.rpt`, `.drc`, or `.json` file on disk.

| Field  | Type     | Required | Description                                                  |
| ------ | -------- | :------: | ------------------------------------------------------------ |
| `path` | `string` |    ✓     | Server-side filesystem path. Format inferred from extension. |

**Response (JSON):** `{"ok": 1, "category": "DRC", "count": 42}` on
success or `{"ok": 0, "error": "..."}` when the report has no violations.

A file that cannot be read, and a top chip with no block or tech (the
`HIER` top of a 3DBlox design), give an error response,
`drc_load_report error: <message id>`; the message itself goes to the log,
which the viewer shows in its Tcl console.

### `drc_update_marker`

Toggle one marker's `visited` or `visible` flag.

| Field       | Type       | Required | Description                                          |
| ----------- | ---------- | :------: | ---------------------------------------------------- |
| `path`      | `string[]` |          | Names of the categories from the top-level one down to the one that holds the marker directly. |
| `category`  | `string`   |          | Top-level name, for a marker directly on it. Used only when `path` is absent or empty. |
| `marker_id` | `int`      |    ✓     | Marker id from `drc_markers` `markers[].id`.         |
| `field`     | `string`   |    ✓     | `"visited"` or `"visible"`.                          |
| `value`     | `bool`     |    ✓     | New value.                                           |

Marker ids restart in every category, so `path` or `category` must name
the category that holds the marker; without either, the response is an
error.

**Response (JSON):** `{"ok": 1, "id": <id>, "field": <field>, "value": <bool>}`.

### `drc_update_category_visibility`

Bulk-set every marker in a category — and, unless `direct_only`, in its
subcategories — to a single `visible` value.

| Field         | Type       | Required | Description                                                                                     |
| ------------- | ---------- | :------: | ----------------------------------------------------------------------------------------------- |
| `path`        | `string[]` |          | Category names from the top-level category down to the target, e.g. `["PSM","VDD","Unconnected shape"]`. |
| `category`    | `string`   |          | Top-level name. Used only when `path` is absent or empty.                                       |
| `visible`     | `bool`     |    ✓     | New visibility.                                                                                 |
| `direct_only` | `bool`     |          | Set only the markers directly in the category, not those of its subcategories. Default `false`. |

One of `path` or `category` must name a category. Subcategory names are
unique only among siblings — `check_power_grid` builds both
`PSM/VDD/Unconnected shape` and `PSM/VSS/Unconnected shape` — so a
subcategory can be addressed only by its full `path`.

**Response (JSON):** `{"ok": 1, "category": "<leaf name>", "path": [...], "visible": <bool>, "count": <updated>}`.

When no category matches, the response is an error with
`Category not found: <path joined by "/">`.

### `drc_highlight`

Center the layout viewport on a marker and set the highlight rect.

| Field       | Type       | Required | Description                                            |
| ----------- | ---------- | :------: | ------------------------------------------------------ |
| `path`      | `string[]` |          | Category of the marker, as in `drc_update_marker`.     |
| `category`  | `string`   |          | Top-level name. Used only when `path` is absent or empty. |
| `marker_id` | `int`      |    ✓     | Marker id; pass `-1` to clear the highlight.           |

`path` or `category` is needed for every id but `-1`; without either,
no marker matches.

**Response (JSON):** on hit:
```json
{"ok": 1, "bbox": [xMin, yMin, xMax, yMax], "name": "...", "visited": true, "layer": "metal1"}
```

`layer` is omitted when the marker has no tech layer. On miss (or
explicit clear with `-1`): `{"ok": 0}`.

---

## Files

### `list_dir`

Server-side directory listing (used by the file-open dialog).

| Field  | Type     | Required | Description                                                              |
| ------ | -------- | :------: | ------------------------------------------------------------------------ |
| `path` | `string` |    ✓     | Absolute path. Empty string ⇒ current working directory of the server. |

**Response (JSON):**
```json
{
  "path":   "/canonical/absolute",
  "parent": "/canonical",
  "host":   "farm-42",
  "entries": [
    {"name": "subdir",    "is_dir": true},
    {"name": "report.rpt","is_dir": false, "size": 12345},
    ...
  ]
}
```

Hidden entries (`.`-prefixed) and unreadable entries are skipped.
Directories are listed before files; both groups sort alphabetically.
`host` is the server's host name, left out when it cannot be read. The file
dialogs show it in their title, since a browser reached through an ssh tunnel
may run on another machine.

---

## Debug graphics

### `debug_continue`

Resume execution after a debug-pause hook (`gui::Gui::pause()` etc.).
Inline-dispatched (does not enter the worker thread pool). No request
fields.

**Response (JSON):** `{"ok":1}`.

### `debug_charts`

Snapshot the registered debug charts. Inline-dispatched. No request
fields.

**Response (JSON):**
```json
{
  "charts": [
    {
      "name":     "...",
      "x_label":  "iteration",
      "y_labels": ["loss", "violations"],
      "x_format": "{}",  "y_formats": ["{:.2e}", "{}"],
      "points":   [{"x": 0, "ys": [0.5, 12]}, ...]
    },
    ...
  ]
}
```

---

## TileVisibility flags

These flags appear together (typically prefixed with `vf` in the JS
client) on every request that takes a viewport: `tile`, `select`, and
`snap`. All are `bool`. Each handler defaults a missing flag to its
struct default — the column below — but the JS reference frontend
always sends the full set.

| Field                  | Default | Notes |
| ---------------------- | :-----: | ----- |
| `stdcells`, `macros`   | `true`  | Instance categories (Liberty-aware when STA is loaded). |
| `pad_input`, `pad_output`, `pad_inout`, `pad_power`, `pad_spacer`, `pad_areaio`, `pad_other` | `true` | Pad sub-types. |
| `phys_fill`, `phys_endcap`, `phys_welltap`, `phys_tie`, `phys_antenna`, `phys_cover`, `phys_bump`, `phys_other` | `true` | Physical-only cell sub-types. |
| `std_bufinv`, `std_bufinv_timing`, `std_clock_bufinv`, `std_clock_gate`, `std_level_shift`, `std_sequential`, `std_combinational` | `true` | Std-cell sub-types (need Liberty/STA). |
| `net_signal`, `net_power`, `net_ground`, `net_clock`, `net_reset`, `net_tieoff`, `net_scan`, `net_analog` | `true` | By `dbSigType`. |
| `routing`, `routing_segments`, `routing_vias`, `special_nets`, `srouting_segments`, `srouting_vias` | `true` | Wires & vias. |
| `pins`, `pin_markers`, `pin_names` | `true` | BTerm shapes & labels. |
| `inst_names`, `inst_pins` | `true` | Instance labels & ITerm shapes. |
| `inst_pin_names`       | `false` | ITerm labels, off as in the Qt GUI. |
| `blockages`, `placement_blockages`, `routing_obstructions` | `true` | dbBlockage / dbObstruction. |
| `rows`                 | `false` | Enables the row-outline overlay; gates `site_<name>` lookup. |
| `tracks_pref`, `tracks_non_pref` | `false` | Routing-track overlay. |
| `debug`, `debug_renderers`, `debug_live` | `false` | Debug graphics overlay. |
| `site_<name>` (multi-key) | `false` | Per-row-site visibility. Only consulted when `rows == true`. |

---

## 2D Field Solver

### `fsv_solve_2d`

Solve a 2D electrostatic cross section in the x-z plane above a grounded plane
at `z = 0` using `fsv::Solver`, returning per-unit-length capacitance (fF/µm)
and binned surface charge density (fF/µm² at 1 V) along all four faces of each
wire.

| Field          | Type       | Required | Default  | Description |
| -------------- | ---------- | :------: | -------- | ----------- |
| `wires`        | `object[]` |    ✓     | —        | 1–64 wires, each `{name, x, z, width, height}` in µm (`x` is center, `z` is bottom face `> 0`). |
| `use_itf`      | `bool`     |          | `false`  | Solve against the ITF stack loaded via `fsv_load_itf` instead of uniform `eps`. |
| `eps`          | `double`   |          | `3.9`    | Uniform relative permittivity (`> 0`), ignored when `use_itf` is `true`. |
| `target_index` | `int`      |          | `0`      | Index into `wires` of the 1 V target conductor. |
| `bins`         | `int`      |          | `20`     | Surface charge bins per wire face (clamped to `[4, 100]`). |
| `ground_bins`  | `int`      |          | `0`      | Optional ground-plane (`z = 0`) charge bins across `[ground_x_lo, ground_x_hi]` (clamped to `[0, 200]`). |
| `ground_x_lo`  | `double`   |          | `0.0`    | Left X bound (µm) for ground-plane charge binning. |
| `ground_x_hi`  | `double`   |          | `0.0`    | Right X bound (µm) for ground-plane charge binning. |
| `tol_total`    | `double`   |          | `0.01`   | Target relative standard error for total capacitance. |
| `min_walks`    | `int`      |          | `65536`  | Minimum FRW walks. |
| `max_walks`    | `int`      |          | `500000` | Maximum FRW walks. |

**Response (JSON):**
```json
{
  "total": 0.1694,
  "total_sigma": 0.0011,
  "ground": 0.0420,
  "ground_sigma": 0.0008,
  "couplings": [
    {"index": 1, "name": "w1", "cap": 0.0641, "sigma": 0.0009}
  ],
  "charges": [
    {"index": 0, "name": "target", "bottom": [...], "top": [...], "left": [...], "right": [...]}
  ],
  "walks": 70000,
  "hops": 1234567,
  "seconds": 0.004,
  "target_index": 0
}
```

Invalid or overlapping geometry returns `{"error": "<message>"}` as a JSON
response.

### `fsv_get_itf`

Return the active 2D field solver ITF stack (`loaded: true` plus the fields of
`fsv_load_itf`), importing the stack loaded via Tcl `read_itf` if none has been
loaded or cleared in this session. Returns `{"loaded": false}` when no ITF is
active.

### `fsv_load_itf`

Load an ITF process stack for the 2D field solver from a server file `path` or
inline `content` string (with optional display `name`). Returns `technology`,
`source`, `background_eps`, `dielectrics`, `conductors` (with `bottom`, `top`,
`thickness`, `min_width`, `min_spacing`, and `conformals`), and `warnings`.

### `fsv_clear_itf`

Unload the active ITF stack and revert `fsv_solve_2d` to uniform permittivity.
Returns `{"ok": true}`.

---

## Error contract

The server treats wire-protocol violations as recoverable: the offending
request gets a `kError` response, the rest of the session continues.

- **Malformed message** (invalid JSON, non-object root, missing/wrong-typed
  `id` or `type`): `kError` body
  `Malformed request (missing or invalid id/type)`.
- **Unknown type**: `kError` body `Unknown request type: <type>`.
- **Handler exception** (boost::json `at()` on a missing field, type
  conversion failure, internal `runtime_error`, …): `kError` body
  `server error: <exception what()>`.

Every `kError` response logs a server-side warning:

```
[WARNING WEB-0043] request id=<id> type=<type> failed: <body>
```

`type` is the original `type` string from the request when it was
parseable, otherwise `unknown`. The full request payload is *not*
logged; clients should reproduce locally if a payload is needed for
diagnosis.

The reference JS client surfaces `kError` responses as a Promise
rejection through `WebSocketManager.request(...)`. Custom clients
should handle frame type `2` similarly.
