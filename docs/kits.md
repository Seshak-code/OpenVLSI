# Process kits

Everything OpenVLSI knows of a manufacturing process's layers, design rules, checks and digital flow is in a **kit**: a folder with a `kit.json`, and the files that names. SG13G2, SkyWater 130
and ASAP7 come with the app as kits, and yours is no different from them: silicon, gallium nitride, nanotubes, light guides, or a process of your own.

## Making one

- **File > New Process Kit…** (`kit_create`): a name, and either nothing more (a small start of two metals and a via) or `extends`, a kit to start from. A kit that extends another holds only what
  differs, so a process with one thinner metal is one line.
- **Change it** in any text editor, or by **File > Change Process Kit…** (`kit_set`): a path of names and a value, as `["layout", "metals", "Metal1", "min_width_um"]` to `0.25`. A row that is not
  there is added; `null` takes one out. The app reads a kit again as soon as it changes.
- **Check it: File > Check Process Kit…** (`kit_check`): every problem at once, each with its place (`layout.metals[2].min_width_um is missing`), and what the kit does *without*, with what that means.
  A kit with a problem is not used until it is mended.
- **Use it:** in the Library Manager, right click a library, Attach Process… (`layout_tech_set`).

A kit is looked for beside the workspace (`kits/<name>/`), then in your own folder (`~/OpenVLSI/kits`, or `OPENVLSI_KITS`), then among those built in; the first with a name wins. To give a kit to
someone, give them the folder. A kit can hold scripts (its decks, its power grid) that KLayout and OpenROAD run on your computer: use kits only from people you trust.

## kit.json

Lengths are in microns, areas in square microns. Only `layout` is needed to draw, route and check by hand; everything else adds something.

| Field | What it is |
|---|---|
| `name`, `title`, `about` | `name` is the folder's name |
| `extends` | a kit to start from: objects are merged key by key, and the tables below row by row, a row found by its name (`metals` and `vias` by their `layer`). `{"name": "x", "remove": true}` takes a row out |

### `layout`

| Field | What it is |
|---|---|
| `process` | the name libraries are attached to (default: the kit's) |
| `unit_um`, `grid_um` | the database unit (default 0.001) and the manufacturing grid; every length must be on the grid |
| `pin_datatype`, `label_datatype` | where a metal's pins and labels go (default 2 and 25) |
| `any_angle` | `true` where shapes are curved or slanted: the generated check does not ask for corners on the grid |
| `layers` | `name`, `gds` (`"8/0"`), `color`, `about`; in the order of the palette |
| `metals` | from the bottom up: `layer`, `min_width_um`, `min_space_um`, `min_area_um2`; `wide_over_um` and `wide_space_um` together: a shape wider than the first keeps the second |
| `vias` | from the bottom up, each from a metal to the next: `layer`, `from`, `to`, `cut_um`, `space_um`, `array_space_um` (in arrays over 3 by 3), and how far each metal goes beyond the cut: `from_enclosure_um` all round, `from_endcap_um` at two ends; `to_...` for the upper |
| `rules` | rules of the process's own, below |

A rule is `{"name": "G.x", "check": "extension", "layer": "Gate", "other": "Tube", "um": 0.4, "about": "a gate goes beyond its tubes"}`:

| `check` | Says |
|---|---|
| `width`, `space`, `size` | the `layer` is at least `um` wide, at least `um` apart, exactly `um` each way |
| `area` | a piece of it is at least `um2` |
| `enclosure` | the `layer` lies within `other`, at least `um` from its edge |
| `extension` | the `layer` goes at least `um` beyond `other` |
| `separation` | the two are at least `um` apart, and never overlap |
| `overlap` | where they overlap, by at least `um` |
| `inside`, `forbidden` | the `layer` is all within `other`; or never on it |

### `checks`

| Field | What it is |
|---|---|
| `drc` | `deck`: a KLayout DRC script of the foundry's (run with `-rd in_gds=` and `-rd report_file=`), with `defines` and `edits`. **Without one, OpenVLSI makes the check** from the metals, the vias and the `rules` above. With one, the deck alone decides: a kit that extends another keeps its deck, so a rule you change there guides the drawing and the router but not the check (`"deck": ""` has OpenVLSI make it) |
| `lvs` | `deck`: a KLayout LVS script; `cell_netlists`, `flatten`. Without one, `none_because` says why |

### `digital`

What Verilog to layout needs, on OpenROAD-flow-scripts: `time_unit`, `supply_v`, `liberty`, `corners` (each a `name`, its `liberty` and, for transistor-level runs, `transistors`), `wire_rc`, `tech_lef`,
`cell_gds`, `cell_verilog`, `layer_properties`, `flow_config`, `clock_gate`, `scan_clock_gate`, `blocks`. A file is looked for in the kit's own folder, then in the flow's platform of the kit's name; `~/`
is your home folder. `kit_get ihp-sg13g2` shows one filled in.

## What is not in a kit yet

The generators of transistors, resistors and capacitors, the device library that simulates, LVS's reading of devices, extraction, pad rings and fill are still SG13G2's own code: on another process
those commands refuse, and say so. Cells there are drawn by hand (or by a script through the API), and placed and routed as blocks. This is the next piece of work.
