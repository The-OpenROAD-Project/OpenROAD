# Web Viewer

The web viewer module in OpenROAD (`web`) provides a browser-based interface
for exploring chip layouts and performing design analysis. It renders the design
as PNG tiles served over WebSocket, enabling smooth zoom and pan of large
designs without a native GUI.

## Commands

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

### Web Server

Start the web viewer server. This opens a WebSocket server, reports the viewer
url and, when the browser would open on this machine, launches the viewer in
the default browser (see *Running on a remote machine*). The command blocks
until the server stops, so the design can be explored interactively; Tcl
commands typed in the browser console run on the server.

```tcl
web_server
    [-port port]
    [-bind address]
    [-token hex]
    [-browser]
    [-no_browser]
    [-stop]
```

#### Options

| Switch Name | Description |
| ---------- | -------------------------------------------------- |
| `-port` | TCP port to listen on. Default: `0`, which picks a free port. |
| `-bind` | IP address to listen on. Default: `127.0.0.1` (loopback only). Accepts an IP literal, not a hostname. |
| `-token` | Access token to use instead of minting one: 32 to 128 hexadecimal digits. For a caller that hands out the url itself, such as a proxy; no url carrying it is printed. |
| `-no_browser` | Do not launch a browser; just report the viewer url. |
| `-browser` | Launch a browser even where it is skipped by default (see below). |
| `-stop` | Stop a running server and return from the blocked `web_server` call. |
| `-dir` | Deprecated and ignored; the web assets are embedded in the binary. |

#### Access token

You never type the token. The browser `openroad` launches opens the viewer
directly; when none is launched (ssh, batch jobs), open the url printed after
`WEB-0001`, which already carries it:

```
[INFO WEB-0001] Server started on http://localhost:39217/?token=<redacted>
To reach it from another machine, forward the port: ssh -L 39217:localhost:39217 farm-42
Viewer url, not logged: http://localhost:39217/?token=2f1c...
```

The token keeps other users of the machine out: they can all reach
`127.0.0.1`, and the viewer's console runs Tcl as you. Without it the page, the
image download and the WebSocket are refused, so a bookmark from an earlier
session will not connect; every session mints a new one.

- The launched browser gets a single-use *ticket* instead, so the token never
  appears on a command line (`ps`). The ticket stops working once used, when
  the launch fails or is skipped, or after five minutes.
- If the viewer opens on `Unauthorized` right after a launch and `WEB-0129`
  reports the ticket already used, someone else used it first: restart the
  server, which mints a new token.
- The url with the token goes to stdout only. The logger, and with it a `-log`
  file and the browser console, gets it `<redacted>`; redirecting stdout to a
  file others can read takes the token along. It travels in clear text over
  HTTP, so it does not replace the loopback bind.

The viewer also refuses to run inside another site's frame and runs no script
that does not come from the server itself (a Content-Security-Policy with
`script-src 'self'`), so markup that ends up in a design name cannot run code.

#### Running on a remote machine

By default no browser is launched from an ssh session, from a batch job, or
where there is no display: the browser the user is looking at runs on another
machine, and a second one started here cannot open the profile that one
already holds. Open the reported url there instead; `WEB-0001` always says how
to reach it:

```shell
$ ssh farm-42 "openroad -web design.tcl"
[INFO WEB-0001] Server started on http://localhost:39217/?token=<redacted>
To reach it from another machine, forward the port: ssh -L 39217:localhost:39217 farm-42
Viewer url, not logged: http://localhost:39217/?token=2f1c...
[INFO WEB-0120] Not launching a browser here (this is an ssh session); open the url above.
Pass -browser (-web_browser) to launch one anyway.
```

Run that `ssh -L` line locally, then open the url in the browser already
running there. Setting `OPENROAD_NO_BROWSER` (`1`, `true`, `on`, `yes`)
suppresses the launch everywhere; `-browser` (or `-web_browser`) forces it
back on.

This includes `ssh -X`: a forwarded display is not enough, because the browser
started on the remote host still wants the profile in `$HOME` that the browser
on the workstation already holds — with a shared home it refuses to start at
all. Pass `-browser` to try anyway. The forwarded display is recognised even
where the ssh variables did not follow, as inside `docker_shell` or under
`sudo`: sshd numbers it from `localhost:10`.

Two kinds of ssh session do launch, because the browser they reach is the
user's own:

- a VS Code terminal (`VSCODE_IPC_HOOK_CLI` set and `$BROWSER` pointing at
  VS Code's `helpers/browser.sh`): the url goes to that helper, which opens it
  where the editor runs and forwards the port. A `$BROWSER` set by a shell
  profile does not count;
- a desktop of your own on this host, such as VNC or x2go started over ssh: a
  bare `:N` display whose X socket belongs to you. Someone else's display never
  counts.

A batch job is skipped before either: `LSB_JOBID`, `SLURM_JOB_ID`, `JOB_ID` or
`PBS_JOBID` means a scheduler picked the host this runs on, and schedulers copy
the submitting shell's environment — `$DISPLAY` and the VS Code variables
included. So is any session whose `$DISPLAY` names another machine, which is
the same situation reached without a scheduler. The Windows side of a WSL
session, which launches with or without an X server, is the user's own, not
another machine. `WEB-0120` says which of these decided.

Inside a `tmux` or `screen` session that outlived the connection that started
it, `SSH_CONNECTION` and `SSH_CLIENT` can be missing or point at the old
connection. With no display, or a forwarded one, the launch is still skipped;
with a stale local one it is attempted and usually fails: `WEB-0003` reports that, and the url and the
tunnel are printed with `WEB-0001` as always. To settle it, set `OPENROAD_NO_BROWSER` in
the shell profile used on those hosts, or pass `-no_browser`.

A tab left open across a restart on the same port says so and stops retrying,
because the new server minted a new token. With the default `-port 0` the
restarted server listens elsewhere, and the tab only sees a server that is
gone.

With `-bind` on a routable address the viewer is reachable without a tunnel,
and `WEB-0001` says so instead of printing an `ssh -L` line that would point
at a loopback port nobody is listening on.

Binding past loopback is the other way to be reachable, and the one to avoid
unless the network is trusted — the token is then the only thing between the
port and a shell. With `--network host`, as ORFS's `docker_shell` runs, a
container needs none of this: the default bind is reachable from the host. On
its own network (Docker's default bridge) the loopback bind cannot be reached
from the host — the connection is refused with no message from the server —
and an ssh tunnel does not reach inside. Bind past loopback and publish the
port:

```tcl
web_server -port 8080 -bind 0.0.0.0
```

```shell
docker run -p 8080:8080 ...        # then browse to the url openroad printed
```

The command-line entry point takes the same options as `-web_*`, except
`-token`: other users of the machine can read a command line.

```shell
openroad -web -web_port 8080 -web_bind 0.0.0.0
openroad -web -web_no_browser
```

### Save Image

Save the layout to a PNG file. By default, the command uses the GUI (Qt)
renderer. Pass `-web` to use the web tile renderer instead, which runs
entirely server-side without a display and is suitable for headless CI.
OpenROAD built without Qt always uses the web tile renderer.

```tcl
save_image
    [-web]
    [-area {x0 y0 x1 y1}]
    [-width width]
    [-resolution microns_per_pixel]
    [-display_option option]
    path
```

#### Options

| Switch Name | Description |
| -------------- | ---------------------------------------------- |
| `-web` | Use the web tile renderer instead of the GUI renderer. Does not require a display or a running web server. Implied when OpenROAD is built without Qt. |
| `-area` | Bounding box in microns `{x0 y0 x1 y1}`. Default: the whole design -- the die area unioned with the block bounding box -- plus a 5% margin. An area outside the design holds only the background and any labels placed in it. |
| `-width` | Output image width in pixels. Cannot be used with `-resolution`. |
| `-resolution` | Resolution in microns per pixel. Minimum: 1 DBU per pixel. Cannot be used with `-width`. |
| `-display_option` | Repeatable visibility overrides as `{control value}` pairs. See [Display option keys](#display-option-keys) below. |
| `path` | Output PNG file path. With `-web`, a path that does not end in `.png` gets `.png` added. |

When using `-web`, if neither `-width` nor `-resolution` is specified, the
image defaults to 1024 pixels wide. The maximum image dimension is 16384
pixels; larger requests are clamped automatically.

With no Qt window open, `-web` draws what the `gui::set_display_controls`
calls have chosen, with the same paths and defaults as the Qt display controls,
and over it the registered renderers (the heat maps among them: each
renderer's `drawLayer` for every visible layer, then its `drawObjects`), the
DRC markers of `gui::select_marker_category`, then the selection and highlight
groups from `select`, as the Qt GUI does. That is how one script, such as
ORFS's `save_images.tcl`, can save the same views with either renderer.
Unlike the Qt GUI, which draws a renderer's `drawLayer` with its layer, `-web`
draws every `drawLayer` over all the layers' shapes, and it calls `drawLayer`
only for the layers of the top block and its child blocks, not for those of
3DBlox chiplets. With a Qt window open, Qt draws the renderers, and `-web`
draws none of them.

The image is opaque: it is painted on the `Misc/Background` color a script has
set, else on the Background color of the browser that last synced its display
state, and on black — the default of both GUIs — when neither has, as with a
plain headless run.

#### Display option keys (web mode)

Display options control which elements are rendered when using `-web`, for
that image only. Each option is a `{key value}` pair where the value is a Tcl
boolean (`true`/`false`, `1`/`0`, `yes`/`no`, `on`/`off`); any other value is
an error. The key is either one of the visibility fields below or a display
control path such as `Nets/Power` or `Instances/*`, matched the way
`gui::set_display_controls` matches it. Any other key is an error.
A path may name a renderer's control, such as
`{{Heat Maps/Placement Density} true}`; as with
`gui::set_display_controls`, turning one heat map on turns the others off,
and the shared controls are left as they were. A heat map that only the
image turns on is built for that image from the current design. With a Qt
window open, renderer controls are ignored with a warning (WEB-0135).

| Key | Default | Description |
| --- | ------- | ----------- |
| `stdcells` | true | Standard cells |
| `std_physical` | `stdcells` | Liberty cells with no ports, such as decaps |
| `std_other` | `stdcells` | Cells with no Liberty cell that are not core masters |
| `macros` | true | Macros |
| `routing` | true | Signal routing |
| `special_nets` | true | Power/ground straps |
| `pins` | true | IO pin shapes |
| `pin_markers` | true | IO pin direction markers |
| `inst_pins` | true | Instance pins |
| `blockages` | true | Blockages |
| `net_signal` | true | Signal nets |
| `net_power` | true | Power nets |
| `net_clock` | true | Clock nets |
| `rows` | false | Row outlines |
| `tracks_pref` | false | Preferred-direction tracks |
| `rudy` | false | Estimated congestion (RUDY) heatmap overlay |
| `routing_congestion` | false | Global routing congestion heatmap overlay |
| `module_view` | false | Color each instance by the `dbModule` it belongs to |
| `cluster_view` | false | Color each instance by the `dbGroup` it belongs to |

Group coloring reads the `dbGroup`s stored in the database, whatever put them
there — power domains, regions, the clustering
[`rtl_macro_placer -keep_clustering_data`](../mpl/README.md) writes, or any
other command that creates groups. Each group gets its own palette color, and a
group whose subtree is not expanded lends its color to all of its descendants —
the same default the viewer's Instance Groups view shows. When the design has no
groups the option warns and the image is rendered as if it were off.

In the viewer both of the Hierarchy panel's views drive this coloring — Verilog
Modules through `module_view`, Instance Groups through `cluster_view`. A row's
checkbox decides whether that module or group paints, and in the Instance
Groups view a double click takes the view to the group. The colors show only
while the matching overlay is on, and the view's status line says so when it is
off. One "Hierarchy view" checkbox in Display Controls turns on whichever
overlay goes with the source the tab is showing; the two flags above are how the
headless `save_image` path asks for either one directly.

Turning that checkbox on loads the tree of the source the tab is showing, so it
paints without anyone pressing Update. It is the one control a new session does
not inherit: it always starts off, since a restored "on" would tick a box over a
layout with nothing painted on it.

#### Examples

```tcl
# Save using the GUI renderer (default)
save_image layout.png

# Save using the web renderer (headless)
save_image -web layout.png

# Save at 1024px wide with the web renderer
save_image -web -width 1024 layout.png

# Save at 0.1 um per pixel
save_image -web -resolution 0.1 layout.png

# Save a specific region (in microns)
save_image -web -area {0 0 100 100} -width 2048 region.png

# Hide routing and power nets
save_image -web -display_option {routing false} \
                -display_option {net_power false} \
                layout.png

# The same, by display-control paths
save_image -web -display_option {{Shape Types/Routing/*} false} \
                -display_option {Nets/Power false} \
                layout.png

# Save with RUDY congestion heatmap overlay
save_image -web -display_option {rudy true} layout_rudy.png

# Plot the instance groups, here MPL's clustering (one color per group)
rtl_macro_placer -keep_clustering_data
save_image -web -width 1200 \
                -display_option {cluster_view true} \
                clusters.png

# Save with global routing congestion heatmap overlay
save_image -web -display_option {routing_congestion true} layout_congestion.png
```

### Save Animated GIF

Build an animated GIF from a sequence of layout snapshots, so an optimization
loop can be watched frame by frame.

The command is a three-call state machine. `-start` opens a stream and returns
an integer key; each `-add` captures the current state of the design as one
frame; `-end` finalizes the file. Several streams can be open at once, told
apart by their keys.

This is the same command the Qt GUI provides, and it dispatches to whichever
viewer is up: the Qt GUI grabs its own window, while the web renderer
composites the frame server-side, needing neither a display nor a running
server — so it also covers a Qt build launched without `-gui`.
`-display_option` is web-only, so on the Qt path it warns and is ignored.

```tcl
save_animated_gif
    (-start|-add|-end)
    [-area {x0 y0 x1 y1}]
    [-width width]
    [-resolution microns_per_pixel]
    [-delay delay]
    [-key key]
    [-display_option option]
    [path]
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `-start` | Open a new GIF stream and return its key. Requires `path`; the frame options are ignored. |
| `-add` | Capture the design's current state as one frame. Takes no `path`. |
| `-end` | Finalize and close the GIF. Takes no `path`. |
| `-area` | Bounding box in microns `{x0 y0 x1 y1}`. The default is the whole design -- the die area unioned with the block bounding box -- plus a 5% margin. An area outside the design holds only the background and any labels placed in it. |
| `-width` | Frame width in pixels. The type is `int`, and must be positive. Cannot be used with `-resolution`. The default is `1024`. |
| `-resolution` | Resolution in microns per pixel. The type is `float`, and must be positive; it is raised to 1 DBU per pixel if finer. Cannot be used with `-width`. |
| `-delay` | Time each frame is shown, in hundredths of a second. The type is `int`, and must be positive. The default is `250`, i.e. 2.5 seconds. |
| `-key` | Which open stream to act on, as returned by `-start`. The type is `int`. The default is the most recently opened stream. |
| `-display_option` | Repeatable visibility overrides as `{control value}` pairs, the same keys `save_image -web` accepts. See [Display option keys](#display-option-keys-web-mode) above. |
| `path` | Output GIF file path. Required with `-start`, rejected otherwise. |

The defaults above are the web renderer's; on the Qt path the GUI's own apply
— `-area` defaults to what is visible on screen, and `-resolution` to the
zoom the GUI is at.

On the web path, the first frame fixes the GIF's dimensions; a later frame that
comes out a different size — because the design's bounding box grew, say — is
rescaled to match rather than starting a second GIF. Area outside the design
carries the viewer's background, as the Qt path's does. Ending a stream that
never received a frame writes no file and warns. The maximum frame dimension is 16384
pixels, as for `save_image`; larger requests are clamped.

#### Examples

```tcl
# One GIF, one frame per placement iteration
set gif [save_animated_gif -start placement.gif]
for {set i 0} {$i < 10} {incr i} {
  global_placement -incremental
  save_animated_gif -add -key $gif -width 800 -delay 50
}
save_animated_gif -end -key $gif

# A single stream needs no key
save_animated_gif -start route.gif
save_animated_gif -add -resolution 0.1
save_animated_gif -add -resolution 0.1
save_animated_gif -end

# Zoom in on a region and show only routing
save_animated_gif -add -area {0 0 100 100} \
                       -display_option {stdcells false} \
                       -display_option {routing true}
```

### Save Report

Generate a self-contained HTML timing report. The report uses the same
JavaScript frontend as the live web viewer but serves all data from a cache
embedded in the HTML file. No running server is required to view the report.

```tcl
web_save_report
    [-setup_paths count]
    [-hold_paths count]
    path
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `-setup_paths` | Maximum number of setup timing paths per path group to include, at most 10000 in all. Default: `100`. |
| `-hold_paths` | Maximum number of hold timing paths per path group to include, at most 10000 in all. Default: `100`. |
| `path` | Output HTML file path. |

The report includes:

- **Layout view** with pre-rendered tiles at a fixed zoom level. Layer
  visibility can be toggled using the same display controls as the live viewer.
  Zoom is disabled; pan is allowed.
- **Timing table** with setup and hold paths. Clicking a path highlights it
  on the layout via a pre-rendered overlay image.
- **Slack histogram** with setup/hold tabs.
- **Display controls**, hierarchy browser, clock tree, and other panels from
  the live viewer (features that require server interaction show empty states).

The report is self-contained: the stylesheets and the script are inlined, so it
opens from the filesystem with no server and no network. The schematic and 3D
panels need a live server, so their libraries are left out of the report and
the panels say so when opened there.

#### Examples

```tcl
# Generate a report with default settings
web_save_report timing.html

# Include more paths
web_save_report -setup_paths 200 -hold_paths 200 timing.html
```

### Load Chiplet Heatmap

Load a heatmap from a CSV file and attach it to a chiplet of the design. The
new heatmap joins the built-in ones in the viewer's Heat Maps panel; already
connected browsers pick it up without a reload. Returns the short name used to
reference it.

CSV format:
- Row 0: `chiplet_name,heatmap_name`
- Rows 1+: `x0,y0,x1,y1,value` (coordinates in the chiplet's local frame, in
  microns)

The chiplet name is matched against the hierarchical path (`top/soc_inst`),
which is the only identifier guaranteed unique when a master is placed more
than once. The chiplet's world transform is applied automatically so the data
renders in the correct place in a multi-die view.

```tcl
web_load_chiplet_heatmap
    file_path
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `file_path` | path to the CSV file to load. |

#### Examples

```tcl
web_load_chiplet_heatmap thermal.csv
```

### Save Display Controls

Write the display-controls state of the connected viewer to a JSON file, so a
particular set of visibility, selectability, layer-pattern and theme choices
can be reused later or shared.

```tcl
save_display_controls
    filename
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `filename` | Output JSON file path. |

The viewer pushes a snapshot of its state to the server whenever a control
changes, and this command writes the most recent snapshot. It therefore
requires a running server (`web_server`) with a viewer open; otherwise it
errors, or warns if no snapshot has arrived yet. The server caches a single
snapshot, so with several viewers connected the state saved is that of
whichever one synced last.

Because Tcl commands typed into the browser console run on the server, this is
normally invoked from the viewer's own console after arranging the panel.

This command is not `gui::save_display_controls`. With no Qt window open,
`gui::set_display_controls`, `gui::check_display_controls`,
`gui::save_display_controls`, `gui::restore_display_controls` and `gui::fit`
act on a copy of the Qt display-control tree kept on the server, with the
same paths and defaults; `select`, `gui::clear_selections`,
`gui::clear_highlights` and `gui::select_marker_category` act on a selection
kept there too. That copy works in a build without Qt and needs no running
server, but it is separate from what a browser shows. Of the colors, only
`Misc/Background` is kept there.

### Restore Display Controls

Apply a previously saved display-controls file to every connected viewer.

```tcl
restore_display_controls
    filename
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `filename` | Input JSON file path, as written by `save_display_controls`. |

The state is broadcast to all connected clients, each of which re-applies it
and reloads, preserving the current camera position. A key absent from the file
is reset to its default rather than left as-is. The file is validated before it
is broadcast; a malformed or unexpectedly shaped file is rejected with an error
and nothing is applied.

Like `save_display_controls`, this requires a running server.

#### Examples

```tcl
# In the viewer's Tcl console, after setting up the panel
save_display_controls my_view.json

# Later, in another session with the viewer open
restore_display_controls my_view.json
```

### Create Toolbar Button

Add a button to the viewer's toolbar that runs a Tcl script when clicked.

Returns the button's key, either `name` or `buttonN`.

This is the same command the Qt GUI provides, and it dispatches to whichever
viewer is up: the Qt GUI when its window is running, the web viewer otherwise
— including in a Qt build launched without `-gui`.

```tcl
create_toolbar_button
    [-name name]
    -text button_text
    -script tcl_script
    [-icon icon]
    [-tooltip tooltip]
    [-toggle]
    [-script_off tcl_script_off]
    [-echo]
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `-name` | Key used to remove the button later. The type is `string`. The default is a generated `buttonN`. Re-using a registered name is an error. |
| `-text` | Label to put on the button. The type is `string`. Required. |
| `-script` | Tcl script to evaluate when the button is clicked, or — with `-toggle` — when it is switched on. The type is `string`. Required. |
| `-icon` | Icon to show before the label: either literal text (an emoji, say) or an image referenced by a `data:` URI. An `http(s):` URL or a path starting with `/` or `./` is an error: the viewer's Content-Security-Policy blocks remote images and the server serves no image files. The type is `string`. The default is no icon. |
| `-tooltip` | Hover text. The type is `string`. The default is no tooltip. |
| `-toggle` | Make the button a two-state switch: clicking it runs `-script` when turning it on and `-script_off` when turning it off. |
| `-script_off` | Tcl script to evaluate when a `-toggle` button is switched off. The type is `string`. Ignored without `-toggle`. |
| `-echo` | Echo the script into the browser's Tcl console before running it. |

`-icon`, `-tooltip`, `-toggle` and `-script_off` are web-only: the Qt GUI's
buttons are text-only and stateless, so when the dispatch lands on Qt these
warn and are ignored rather than erroring, letting one script drive either
viewer.

### Remove Toolbar Button

Remove a button added by `create_toolbar_button`. Removing a name that is not
registered does nothing.

```tcl
remove_toolbar_button
    name
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `name` | Key of the button to remove, as returned by `create_toolbar_button`. The type is `string`. |

### Create Menu Item

Add an item to the viewer's menu bar that runs a Tcl script when chosen.

Returns the item's key, either `name` or `actionN`.

This is the same command the Qt GUI provides, and it dispatches to whichever
viewer is up: the Qt GUI when its window is running, the web viewer otherwise
— including in a Qt build launched without `-gui`.

```tcl
create_menu_item
    [-name name]
    [-path menu_path]
    -text item_text
    -script tcl_script
    [-shortcut shortcut]
    [-echo]
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `-name` | Key used to remove the item later. The type is `string`. The default is a generated `actionN`. Re-using a registered name is an error. |
| `-path` | Menu to place the item in, as a `/`-separated hierarchy. The first segment is a top-level menu, created if it does not exist; deeper segments nest as submenus. The type is `string`. The default is `Custom Scripts`. |
| `-text` | Text to put on the item. The type is `string`. Required. |
| `-script` | Tcl script to evaluate when the item is chosen. The type is `string`. Required. |
| `-shortcut` | Key shortcut that triggers the item, e.g. `Ctrl+H`. Displayed beside the label. The type is `string`. The default is none. |
| `-echo` | Echo the script into the browser's Tcl console before running it. |

`-shortcut` is written the way Qt writes it: modifiers (`Ctrl`, `Shift`,
`Alt`, `Meta` — `Cmd` is accepted for `Meta`) joined to a key with `+`, in any
order. On the web path the key is matched as the browser reports it, so name
non-printing keys accordingly: `Escape`, `ArrowUp`, `F5`. A spec naming no key
(`Ctrl+`) or an unrecognized modifier is ignored rather than bound to
something the script did not ask for, and a shortcut is not delivered while a
text field has focus. A custom shortcut that claims a key the viewer already
uses takes it over, rather than triggering both.

### Remove Menu Item

Remove an item added by `create_menu_item`. Removing a name that is not
registered does nothing.

```tcl
remove_menu_item
    name
```

#### Options

| Switch Name | Description |
| ----------- | ------------------------------------------------- |
| `name` | Key of the item to remove, as returned by `create_menu_item`. The type is `string`. |

#### Examples

```tcl
# A button that reports the current worst slack
create_toolbar_button -text "Worst slack" \
                      -script {report_worst_slack} \
                      -icon "⏱" \
                      -tooltip "Report the worst setup slack" \
                      -echo

# A two-state button, running one script when switched on and another off
create_toolbar_button -name drt_debug -text "DRT maze" -toggle \
                      -script {set_debug_level DRT maze 1} \
                      -script_off {set_debug_level DRT maze 0}
remove_toolbar_button drt_debug

# A menu item under a submenu of its own
create_menu_item -name checkpoint -path "Flow/Checkpoints" \
                 -text "Write DB..." -shortcut "Ctrl+S" \
                 -script {write_db checkpoint.odb}
remove_menu_item checkpoint
```

On the web path these can be run before `web_server`, from a startup script:
the registry lives on the server, so it survives page reloads and is served to
clients that connect later. Each change is also pushed to every connected
client, so a button created in one browser's Tcl console appears in all of
them — something the single-window Qt GUI cannot do.

## Features

- **Tile-based rendering** — The server renders 256x256 PNG tiles on demand,
  supporting smooth zoom and pan of designs with millions of instances.
- **Object inspection** — Click on instances, nets, pins, or other objects to
  view their properties in an inspector panel. Hover highlights are rendered
  server-side in tiles.
- **Timing analysis** — View timing paths with slack, delay, and arrival time
  metrics. Highlight critical paths on the layout. Slack histogram charts with
  filtering by path group and clock domain.
- **Clock tree visualization** — Browse clock tree hierarchy, highlight clock
  paths, and view per-level statistics.
- **Hierarchy browser** — Navigate the module tree with instance counts and area
  statistics. Toggle visibility and assign colors per module using a 31-color
  palette. The same panel's Instance Groups view does this for the `dbGroup`s
  in the database, whatever created them.
- **Display controls** — Toggle visibility of cell types (stdcells, macros,
  pads), net types (signal, power, clock), and shapes (routing, pins, blockages,
  rows, tracks). The panel state can be saved to and restored from a file with
  `save_display_controls` / `restore_display_controls`.
- **Focus nets** — Isolate specific nets for inspection, dimming all other
  routing.
- **Tcl console** — Execute Tcl commands interactively from the browser.
- **Custom menu items and toolbar buttons** — Bind Tcl scripts to the viewer's
  menu bar, toolbar and keyboard with `create_menu_item` /
  `create_toolbar_button`. The registry lives on the server, so it is shared by
  every connected browser.
- **Image export** — Save the layout as a PNG with `save_image -web` or as an
  animated GIF with `save_animated_gif`, both headless. Panels export
  themselves client-side, from a button in the panel rather than a Tcl command:
  the schematic as SVG or PNG, the 3D view as PNG, the charts as CSV or PNG,
  and the clock tree as PNG.
- **Editing utilities** — Inspect, delete and re-apply global-connect rules,
  and insert a buffer on a net, from dialogs in the Tools menu and the
  inspector.

## Architecture

The module has two parts:

- **C++ server** (`src/web.cpp`, `src/request_handler.cpp`,
  `src/tile_generator.cpp`) — A Boost Beast WebSocket server that handles tile
  rendering, object selection, timing/clock-tree queries, and Tcl evaluation.
  Tiles are rendered from ODB geometry and encoded as PNG using lodepng.

- **JavaScript frontend** (`src/main.js`, `src/index.html`, `src/style.css`) —
  A single-page application using Leaflet.js for the map and GoldenLayout for
  resizable panels. Communicates with the server over a binary WebSocket
  protocol.

## Browser libraries

The viewer's JavaScript libraries come from npm, pinned in `package.json` and
`pnpm-lock.yaml`, instead of from CDNs
([#11065](https://github.com/The-OpenROAD-Project/OpenROAD/issues/11065)).
`bazelisk build //:openroad` bundles them with the viewer's sources using esbuild
(`//openroad/web:app_bundle`), inlines the stylesheets into `index.html`, and embeds
the result, so the browser only talks to the OpenROAD process.

The sources go through `tsc` first (`//openroad/web:app_ts`, configured by
`tsconfig.json`), which writes them to `out/` in the output tree: `.ts` modules
are type-checked strictly and compiled, `.js` modules are copied, and esbuild
bundles `out/`. The tests import the modules from there too. The `.js` modules
are also type-checked loosely by `//openroad/web:checkjs`; a file that starts with
`// @ts-nocheck` is skipped until it is converted
([#11885](https://github.com/The-OpenROAD-Project/OpenROAD/issues/11885)).

| Package | Used for |
| --- | --- |
| `leaflet` | the tiled layout view |
| `golden-layout` | the dockable panel layout |
| `netlistsvg` | the schematic, laid out by its own `elkjs` |
| `three` | the 3D viewer, through `three-subset.js` |

The bundled packages' licences, with those of their dependencies, are gathered
into `THIRD_PARTY_LICENSES.txt`, which the server serves at
`/THIRD_PARTY_LICENSES.txt` and every saved report carries in a comment.

A saved report inlines a second bundle, `//openroad/web:report_bundle`, built from
`src/entry-report.js`. It leaves out `vendor-globals.js`, which is the only way
`netlistsvg` and `three` reach the page.

`netlistsvg` is bundled from its compiled sources rather than its prebuilt
browser bundle. `pnpm-workspace.yaml` drops its command-line dependencies
through `overrides`, and `esbuild.config.mjs` hands it `elkjs`'s browser build.

Bazel's ESLint formatter loads Chalk from ESLint's dependencies.
ESLint 10 dropped Chalk, so `packageExtensions` in `pnpm-workspace.yaml` keeps
Chalk 4 available to the formatter.

Both Bazel (`MODULE.bazel`) and Dependabot read the pinned pnpm version from
`"packageManager"` in `package.json` (kept in sync with
`openroad/web/test/package.json`). Keep that version on a release listed in
`aspect_rules_js`'s `versions.bzl` (including `@pnpm/exe.*` binaries for pnpm
12+). pnpm 12 writes a two-document `pnpm-lock.yaml` whose leading document
locks `packageManagerDependencies`.

To add or upgrade a library:

```sh
# edit the version in openroad/web/package.json, then
bazelisk run -- @pnpm//:pnpm --dir $PWD/openroad/web install --lockfile-only
bazelisk mod deps --lockfile_mode=update   # refresh MODULE.bazel.lock
```

## Server API

The browser↔server protocol (WebSocket message types, request fields,
response shapes, error contract) is documented in
[`docs/server-api.md`](docs/server-api.md).

## Example scripts

```tcl
# Start the web viewer on an OS-assigned port
web_server

# Start on a fixed port
web_server -port 8080
```

## Regression tests

There are a set of regression tests in `./test`.

```shell
bazelisk test //openroad/web/test/...
```

`//openroad/web/test:eslint_test` lints the viewer's sources, the tests, and
`esbuild.config.mjs` with the rules in `eslint.config.mjs`, and is also part of
`bazelisk test //:lint_test`. ESLint is a `devDependency` in `package.json`, so
the bundle leaves it out.

## License

BSD 3-Clause License. See [LICENSE](../../LICENSE) file.
