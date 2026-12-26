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
- **Use it:** in the Library Manager, right click a library, Attach Process… (`layout_tech_set`). **File > Install Kit Devices…** (`kit_install`) brings its devices in as cells to place in a schematic,
  each with a symbol; do it again after you change them.

A kit is looked for beside the workspace (`kits/<name>/`), then in your own folder (`~/OpenVLSI/kits`, or `OPENVLSI_KITS`), then among those built in; the first with a name wins. To give a kit to
someone, give them the folder. A kit can hold scripts (its decks, its power grid) that KLayout and OpenROAD run on your computer: use kits only from people you trust.

## kit.json

Lengths are in microns, areas in square microns. Only `layout` is needed to draw, route and check by hand; everything else adds something: `devices` has transistors and their kind drawn for you, from a
size or a whole schematic.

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
| `permittivity` | of the insulator between the wires, relative to vacuum (3.9 of silicon dioxide): what a wire holds is solved from it and the wires' places, next |
| `metals` | from the bottom up: `layer`, `min_width_um`, `min_space_um`, `min_area_um2`; `wide_over_um` and `wide_space_um` together: a shape wider than the first keeps the second |
| `vias` | from the bottom up, each from a metal to the next: `layer`, `from`, `to`, `cut_um`, `space_um`, `array_space_um` (in arrays over 3 by 3), and how far each metal goes beyond the cut: `from_enclosure_um` all round, `from_endcap_um` at two ends; `to_...` for the upper; `ohm`, of one cut |
| `rules` | rules of the process's own, below |

**What wires hold and lose** (`verify_extract`). A metal may say `height_um` (its underside, above the substrate) and `thickness_um`, together, and `ohm_sq`, a square's resistance. From those and the
`permittivity` its capacitance is solved for: to ground, to a wire beside it, to one over it. Or give what was measured: `area_ff_um2` and `edge_ff_um`, to ground. What the kit leaves out is taken from its
`digital.tech_lef`, if it has one.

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

### `devices`

`cells` lists the devices that are drawn for you: Create > Device… in the layout editor (`layout_device`, `layout_devices`), and every instance of that name when a layout is generated from a schematic.
Each has a `name` (the cell a schematic places), and how to `make` it:

| `make` | What it draws, and its fields |
|---|---|
| `transistor` | a planar one, of any number of fingers, and with it matched pairs and current mirrors. `polarity` (`n` or `p`), `min_w_um`, `min_l_um`, and `covers`: the layers over its active, as an implant and a well, each `{"layer", "um"}` beyond it, or `x_um` and `y_um` |
| `resistor` | a straight strip of `strip` (default: the gate's layer) with contacts at both ends, `contact_gap_um` past the body; `body`: the layers that mark the body; `covers`: those over all of it |
| `capacitor` | `plate` between two metals, `bottom` (wider by `bottom_over_plate_um`) and `top`, joined to the upper by `cut`s of `cut_um` |
| `script` | anything else, by a Python file of the kit's: next section |

`planar` holds the distances the first two go by: the layers `active`, `gate`, `contact`, `well`; `contact_um` and `contact_space_um`; how far each lies from or beyond the next
(`active_over_contact_um`, `contact_to_gate_um`, `gate_beyond_active_um`, `gate_over_contact_um`, `gate_contact_to_active_um`, `gate_to_active_um`, `gate_space_um`, `active_space_um`); the first metal over
a contact, at a strip's ends (`metal_over_contact_um`) and sides (`metal_beside_contact_um`); `gate_contact_covers`; `contact_ohm`, one contact's resistance. `ties` says how the `substrate` and the `well` are tied, in guard rings too;
`placement`, how far apart a generated layout puts things. SG13G2 and SkyWater 130 are both drawn from nothing but these numbers: read their kits beside each other to see what differs.

Every device may also have:

| Field | What it is |
|---|---|
| `pins` | its symbol's (default: `D`, `G`, `S`, `B` of a transistor, `PLUS`, `MINUS` of a resistor or capacitor); a script's device names its own |
| `params` | what a schematic sets, with their defaults, as text: `{"tubes": "4", "l": "2u"}` |
| `lvs` | how the process's LVS deck has it, a line of its netlist: `"M[@name] [|D] [|G] [|S] [|B] nfet_01v8 w=[@w:um] l=[@l:um]"`. `[|D]` is the net on a pin, `[@w]` a parameter, `[@w:um]` one as a plain number of microns. Not needed without a deck |
| `extracted` | what an extraction adds to that line of what the LVS deck measured, by the deck's own names: `"as=[@as]p ad=[@ad]p"`. With `:um` or `:um2` where the deck was given plain microns, as SkyWater's is. `[@sa]`, `[@sb]` and `[@sd]` are measured whatever the deck: microns from a transistor's gates to the ends of its active, and between two gates, which strain the channel (17 % of a SkyWater p-device's current). What it adds takes the place of the same name in `netlist`. Not without a deck |
| `netlist` | how a simulation has it: `{"prefix": "X", "template": "[|D] [|G] [|S] cnfet tubes=[@tubes]"}` |

`models`, beside `cells`, is what a simulation of them reads: `[{"file": "models/all.lib", "section": "tt"}]`, files of the kit's. A model in **Verilog-A**, as those of new devices are published, is named the
same way (`{"file": "models/cntfet.va"}`): `kit_install` compiles it by OpenVAF, with what it includes from its own folder. Its module's name is then a model type, for a `.model` card in another of the files:
`.model cnt cntfet vth=0.3`, and the device's line is `{"prefix": "N", "template": "[|D] [|G] [|S] cnt tubes=[@tubes]"}`.

**Models someone else publishes** need not be copied into a kit. A model's `file` may start with `$MODELS/`, the folder of the foundry's files, or `$OSDI/`, that of compiled models, and a file of the kit's may
name both in its `.include` and `.lib` lines. `kit_install` asks for the two folders (`models`, `osdi`), says which file is missing from them, and remembers them. `models_from` says who publishes them; without
them a kit's devices can still be drawn and compared. SkyWater's kit is the example: `kits/sky130hd/models/sky130.lib` has the corners `tt`, `ff`, `ss`, `sf`, `fs`, and `ll` and `hh` for the capacitor's least
and most, which a corner of an ADE setup picks by the file `kit_install` returns. Get its models from github.com/google/skywater-pdk-libs-sky130_fd_pr.

**A device of your own shape.** Name a script, and it can be a nanotube transistor, a ring resonator or a coil:

`{"name": "cnfet", "make": "script", "script": "cnfet.py", "polarity": "n"}`

It is run with one argument, a JSON object: `device` (the name), `params` (as the schematic has them: `{"l": "2u"}`), `si` (those that are numbers, in metres and the like: `{"l": 2e-6}`) and `kit` (all of
this file, for its rules). It prints one:

```json
{"shapes": [{"layer": "Tube", "rect": [0, 0, 6, 1]}, {"layer": "Gate", "polygon": [[2, -0.4], [4, -0.4], [4, 1.4], [2, 1.4]]}],
 "terminals": {"S": [{"metal": "Metal1", "rect": [0, 0, 1.5, 1]}], "D": [{"metal": "Metal1", "rect": [4.5, 0, 6, 1]}]}}
```

`terminals` says where the router may reach each pin of the symbol. To refuse a size, end with a message (`sys.exit("one tube at least")`): it is what the user reads.

### `checks`

| Field | What it is |
|---|---|
| `drc` | `deck`: a KLayout DRC script of the foundry's (run with `-rd in_gds=` and `-rd report_file=`), with `defines` and `edits`. **Without one, OpenVLSI makes the check** from the metals, the vias and the `rules` above. With one, the deck alone decides: a kit that extends another keeps its deck, so a rule you change there guides the drawing and the router but not the check (`"deck": ""` has OpenVLSI make it) |
| `lvs` | `deck`: a KLayout LVS script, with `edits`; `cell_netlists`, `flatten`. **Without one, OpenVLSI compares a hand-drawn cell itself**: each generated device is known by its terminals, and the metal that joins them is compared with the schematic. That sees a wire missing, a short, a wrong size, a device too many; not what is drawn inside a device, nor its body and tie (the run says so) |

### `digital`

What Verilog to layout needs, on OpenROAD-flow-scripts: `time_unit`, `supply_v`, `liberty`, `corners` (each a `name`, its `liberty` and, for transistor-level runs, `transistors`), `wire_rc`, `tech_lef`,
`cell_gds`, `cell_verilog`, `layer_properties`, `flow_config`, `clock_gate`, `scan_clock_gate`, `blocks`. A file is looked for in the kit's own folder, then in the flow's platform of the kit's name; `~/`
is your home folder. `kit_get ihp-sg13g2` shows one filled in.

A kit that `extends` one of the flow's own platforms uses that platform's files, and takes Verilog to layout as it does. One with a platform folder of its own (a `config.mk`, as OpenROAD-flow-scripts describes)
keeps it in the kit.

## What an extraction does not know

One insulator is taken to fill everything between the wires. Where a process puts another beside one metal the solved values are off there: on SkyWater 130, against OpenROAD's own table at the least spacing,
met1 to met4 are within 4 %, li1 is 32 % low and met5 19 %. With no LVS deck, what is inside a device (its contacts, its diffusion) is its model's to have; its metal is counted as wiring.

## What is not in a kit yet

The PDK's own cells as libraries (`pdk_install_cells`), pad rings, seal rings and fill are still SG13G2's own code: on another process those commands
refuse, and say so. `pdk_install` is SG13G2's, ASAP7's and ASAP5's, whose models it prepares; `kit_install` is any kit's.
