# Metal fill

This module inserts floating metal fill shapes to meet metal density
design rules while obeying DRC constraints. It is driven by a
[JSON configuration file](#example-json).

The command syntax descriptions below use the following conventions:
```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

## Fill commands

### Density Fill

This command performs density fill to meet metal density DRC rules.

```tcl
density_fill
    -rules rules_file
    [-area {lx ly ux uy}]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-rules` | Required. Specify `json` rule file. |
| `-area` | Optional. If not specified, the core area will be used. |

### LP Fill

This command performs metal fill insertion to satisfy both window-based
density constraints and metal fill DRC rules.

It uses linear programming (LP) to determine target window densities
under user-specified density constraints, with two supported optimization
objectives: minimizing density variation (Min-Var) and minimizing the
total amount of inserted fill (Min-Fill)
[\[1\]](https://vlsicad.ucsd.edu/Publications/Journals/j40.pdf),
[\[2\]](https://www.cs.virginia.edu/~robins/papers/dac2000_camera.pdf).

Based on the LP solution, fill rectangles are placed to achieve the
target window densities using the same JSON rule format as `density_fill`.

The command evaluates discrete window densities before and after fill insertion
using the same algorithm as [`discrete_density_check`](#discrete-density-check). For each layer, it
logs the minimum, maximum, mean, range (`max - min`), and violation counts
before and after fill, showing how the density metrics change.

The LP-based fill implementation was developed with reference to [\[1\]](https://vlsicad.ucsd.edu/Publications/Journals/j40.pdf) and [\[2\]](https://www.cs.virginia.edu/~robins/papers/dac2000_camera.pdf),
particularly their LP formulations and layout density control objectives.

In some cases, the resulting layout may not satisfy the user-specified
density constraints due to insufficient available space for metal fill
insertion while complying with the DRC rules.

```tcl
lp_fill
    -rules rules_file
    -objective min_var|min_fill
    -window_size size
    -resolution tiles_per_side
    [-solver glop|pdlp]
    [-min_density density]
    [-max_density density]
    [-min_tile_density density]
    [-max_tile_density density]
    [-area {lx ly ux uy}]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-rules` | Required. Specify JSON fill rule file. LP fill currently supports non-OPC rules only. |
| `-objective` | Required. `min_var` maximizes the minimum window density [\[1\]](https://vlsicad.ucsd.edu/Publications/Journals/j40.pdf), rather than minimizing statistical variance; `min_fill` minimizes total fill area [\[2\]](https://www.cs.virginia.edu/~robins/papers/dac2000_camera.pdf).|
| `-window_size` | Required. Side length `w` of the square density window, in microns. Must be finite and positive. |
| `-resolution` | Required. Positive integer `r`: number of tiles along each side of a window. Both the tile side length and window step are `w / r`. |
| `-solver` | Optional. `glop` (default) or `pdlp`, both open-source OR-Tools LP solvers. |
| `-min_density` | Optional. Minimum post-fill window density, from `0` to `1`; default `0.20`. |
| `-max_density` | Optional. Maximum post-fill window density, from `0` to `1` and at least the minimum; default `0.70`. |
| `-min_tile_density` | Optional. Minimum post-fill tile density, from `0` to `1`; default `0`.|
| `-max_tile_density` | Optional. Maximum post-fill tile density, from `0` to `1` and at least the tile minimum; default `1`.|
| `-area` | Optional. Rectangle `{lx ly ux uy}` in microns, contained within the die; defaults to the core. Use `[ord::get_die_area]` for the entire die. |


For example, `-window_size 100 -resolution 4` uses 100 × 100 µm windows,
25 × 25 µm tiles, and a 25 µm window step in both directions. Each window
contains exactly 4 × 4 = 16 tiles.

![Window and tile definitions showing a window of side w, tiles of side w/r, and a window step of w/r.](window_and_tile_definitions.png)

The solid outline shows window `k`; the dashed outline shows the next window,
shifted by one tile (`w/r`). Here, `w` is `-window_size` and `r` is `-resolution`.

In general, a window has size `w × w`, a tile has size `(w/r) × (w/r)`,
and the window moves by `w/r` in each direction. Resolution is the number of
tiles per side, thereby the total number of tiles in a window is (`r × r`).

The tile size and window step are calculated as `window_size / resolution`
and rounded down to a multiple of the manufacturing grid specified in the
technology LEF. If no manufacturing grid is specified, one DBU is used.

The effective window size is then adjusted to `tile_size * resolution`
to ensure that each window contains exactly `r × r` tiles. If the window
size is adjusted, a warning is issued.

For example, with a manufacturing grid of 0.005 µm,
`-window_size 50 -resolution 3` results in:

- Tile size and window step: 16.665 µm
- Effective window size: 49.995 µm

The following conditions must be satisfied:

- The tile size must be at least one manufacturing grid unit.
- The effective window size must fit within the core.
- At least two window positions must fit along each axis (X and Y).

If these conditions are not met, the command terminates without inserting
fill. Reduce the window size if an insufficient number of window positions
is available.

If the core dimensions are not exact multiples of the tile size,
partial tiles may be created at the core boundary.

#### Configuration considerations

Each tile has an LP variable representing the fill area to be added.
Increasing `-resolution` creates more tiles, providing finer spatial control
but increasing the LP size and potentially the solver runtime.

For large LP problems, consider using `-solver pdlp` instead of `-solver glop`.
Use the global `set_thread_count` command (for example, `set_thread_count 16`)
to control PDLP solving and fill processing. GLOP remains single-threaded;
fill processing outside the solver can still use the global thread count.
The benefit of additional threads depends on the design and available CPU resources.

Window density constraints apply to the combined density of multiple tiles
and may allow fill to concentrate in individual tiles. Use `-min_tile_density`
and `-max_tile_density` to control this local concentration.

## Density check commands

These commands measure metal density without modifying the design. They use
the core by default; `-area {lx ly ux uy}` selects another rectangle within the
die. For die-wide checks, pass `-area [ord::get_die_area]`. The same option is
available for `lp_fill`, so fill insertion and checking can use the same area.
Density is the metal area divided by the window area.

- **Discrete:** Check windows at fixed steps of one tile (`w/r`) in X and Y.
- **Continuous:** Find the minimum and maximum density over all window positions,
  including positions between discrete steps.

![Discrete grid-aligned windows and continuous freely positioned windows.](discrete_and_continuous.png)

### Discrete density check

Check the fixed window positions against the specified density limits.

```tcl
discrete_density_check
    -window_size size
    -resolution tiles_per_side
    [-layers layer_names]
    [-min_density density]
    [-max_density density]
    [-area {lx ly ux uy}]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-window_size` | Required. Side length of the square density window, in microns. |
| `-resolution` | Required. Number of tiles along each window side. |
| `-layers` | Optional. Routing layer names; defaults to all routing layers. |
| `-min_density` | Optional. Minimum window density from `0` to `1`; default `0.20`. |
| `-max_density` | Optional. Maximum window density from `0` to `1`, at least the minimum; default `0.70`. |
| `-area` | Optional. Rectangle `{lx ly ux uy}` in microns, contained within the die; defaults to the core. Use `[ord::get_die_area]` for the entire die. |

Density calculation uses the global thread count set by `set_thread_count`.

Logs show each layer's minimum, maximum, mean, range (`max - min`),
window count, and violation counts. Density is shown as a percentage and range
in percentage points (`pp`).

### Continuous density check

Report the minimum and maximum density over all window positions.
The implementation is based on ALG3 in
[\[1\]](https://vlsicad.ucsd.edu/Publications/Journals/j40.pdf).

```tcl
continuous_density_check
    -window_size size
    [-layers layer_names]
    [-area {lx ly ux uy}]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-window_size` | Required. Square window side length in microns. |
| `-area` | Optional. Rectangle `{lx ly ux uy}` in microns, contained within the die; defaults to the core. Use `[ord::get_die_area]` for the entire die. |
| `-layers` | Optional. Routing layer names; defaults to all routing layers. |

Logs show each layer's minimum and maximum density as percentages and their
range (`max - min`) in percentage points (`pp`).

## Example JSON

The rules `json` file controls fill and you can see an example
The schema for the `json` is:

```json
{
  "layers": {
    "<group_name>": {
      "layers": "<list of integer gds layers>",
      "names": "<list of name strings>",
      "opc": {
        "datatype":  "<list of integer gds datatypes>",
        "width":   "<list of widths in microns>",
        "height":   "<list of heightsin microns>",
        "space_to_fill": "<real: spacing between fills in microns>",
        "space_to_non_fill": "<real: spacing to non-fill shapes in microns>",
        "space_line_end": "<real: spacing to end of line in microns>"
      },
      "non-opc": {
        "datatype":  "<list of integer gds datatypes>",
        "width":   "<list of widths in microns>",
        "height":   "<list of heights in microns>",
        "space_to_fill": "<real: spacing between fills in microns>",
        "space_to_non_fill": "<real: spacing to non-fill shapes in microns>",
        "stagger": "ON or OFF (default OFF)",
        "stagger_offset": ["<X offset in microns>", "<Y offset in microns>"]
      }
    }, ...
  }
}
```

The opc section is optional depending on your process. The staggered option for the `opc` section is not currently supported.

The width/height lists are effectively parallel arrays of shapes to try in left to right order (generally larger to smaller).

Rule distances are rounded to the nearest database unit (DBU). The resulting
widths, heights, fill pitches, fill-area origins, and active stagger offsets
must align with the technology manufacturing grid. If no grid is specified,
one DBU is used. Candidate origins derived from obstacle boundaries are rounded
inward to the grid so that fill stays within the available area.


The layer grouping is for convenience. For example in some technologies many layers have similar rules so it is convenient to have a Mx, Cx group.

The configuration format originated in KLayout; `stagger` and `stagger_offset`
are OpenROAD extensions. Legacy fields such as `space_to_outline` are accepted
by the parser but ignored.

## Staggered non-OPC fill

The optional `stagger` setting is the string `"ON"` or `"OFF"`, with `"OFF"`
as the default. Specify `stagger_offset` as two finite, nonnegative distances
**in microns**. Use only positive offsets on
the active axis and zero on the other: `[x, 0]` for X stagger or `[0, y]` for
Y stagger, where `x > 0` and `y > 0`. `"ON"` requires `stagger_offset` with
an active offset of at least one manufacturing grid unit after rounding. `[0, 0]` is allowed only
when `stagger` is `"OFF"`.
Nonzero offsets on both axes are rejected even when `stagger` is `"OFF"`.
Staggering is supported only in the `non-opc` section; it is not supported
in the `opc` section.

For example, to enable X stagger:

```json
"non-opc": {
  "datatype": 0,
  "width": [2.00, 1.00, 0.58, 0.3],
  "height": [2.00, 1.00, 0.58, 0.3],
  "space_to_fill": 0.3,
  "space_to_non_fill": 3,
  "stagger": "ON",
  "stagger_offset": [0.5, 0.0]
}
```

For zero-based row `r` and column `c`, shape width `w`, height `h`, and fill
spacings `sx` and `sy`, the lower-left coordinates are defined below.

#### X stagger (`stagger_offset: [x_offset, 0]`)

Shift odd rows horizontally by `x_offset`; even rows remain unshifted.

- `x = origin_x + c * (w + sx) + (r mod 2) * x_offset`
- `y = origin_y + r * (h + sy)`

#### Y stagger (`stagger_offset: [0, y_offset]`)

Shift odd columns vertically by `y_offset`; even columns remain unshifted.

- `x = origin_x + c * (w + sx)`
- `y = origin_y + r * (h + sy) + (c mod 2) * y_offset`


## Experimental results

The following nine configurations compare `density_fill` and the two `lp_fill`
objectives on the TPU, AES, and JPEG ASAP7 designs. Each run starts from the
same unfilled DEF for that design and uses the same [json file](test/asap7_fill.json).
LP scripts use PDLP with `set_thread_count 16` for solving and fill processing. The method links below
point to benchmark scripts in this repository.
The M2 fill parameters are experimental settings for this comparison.
Density metrics use resolution 4, 50 µm windows for TPU/JPEG and 25 µm
windows for AES, and density limits of 20–70%. All runs use the core area,
including terminal edge windows (25 checked positions per design).

**Pre-fill density**

All three methods use the same initial layout for each design.

| Design | Minimum (%) | Maximum (%) | Mean (%) | Range (pp) | Below minimum |
| ----- | -----: | -----: | -----: | -----: | -----: |
| TPU | 15.9543 | 16.5655 | 16.2813 | 0.6112 | 25 |
| AES | 13.7480 | 15.7111 | 14.6921 | 1.9632 | 25 |
| JPEG | 15.7881 | 16.9996 | 16.5647 | 1.2115 | 25 |


**Post-fill density**

| Design | Method | Minimum (%) | Maximum (%) | Mean (%) | Range (pp) | Below minimum |
| ----- | ----- | -----: | -----: | -----: | -----: | -----: |
| TPU | [Density Fill](test/tpu_asap7_density_fill.tcl) | 38.3783 | 38.5028 | 38.4273 | 0.1245 | 0 |
| TPU | [Min-Fill](test/tpu_asap7_lp_fill_min_fill.tcl) | 20.0003 | 22.0413 | 20.8580 | 2.0410 | 0 |
| TPU | [Min-Var](test/tpu_asap7_lp_fill_min_var.tcl) | 38.3091 | 38.4377 | 38.3737 | 0.1286 | 0 |
| AES | [Density Fill](test/aes_cipher_top_asap7_density_fill.tcl) | 40.4238 | 42.6628 | 40.9611 | 2.2390 | 0 |
| AES | [Min-Fill](test/aes_cipher_top_asap7_lp_fill_min_fill.tcl) | 20.0000 | 21.4645 | 20.6547 | 1.4645 | 0 |
| AES | [Min-Var](test/aes_cipher_top_asap7_lp_fill_min_var.tcl) | 40.2633 | 42.5224 | 40.8577 | 2.2590 | 0 |
| JPEG | [Density Fill](test/jpeg_encoder_asap7_density_fill.tcl) | 38.4552 | 38.8619 | 38.6258 | 0.4067 | 0 |
| JPEG | [Min-Fill](test/jpeg_encoder_asap7_lp_fill_min_fill.tcl) | 20.0003 | 21.7014 | 20.8063 | 1.7010 | 0 |
| JPEG | [Min-Var](test/jpeg_encoder_asap7_lp_fill_min_var.tcl) | 38.4101 | 38.7719 | 38.5513 | 0.3618 | 0 |

Range is `maximum - minimum`, in percentage points.


**Design statistics, fill insertion, and runtime**

| Design | Instances | Die size (µm × µm) | Core size (µm × µm) | Core area (µm²) |
| ----- | -----: | -----: | -----: | -----: |
| TPU | 98,472 | 99.154 × 99.370 | 89.154 × 89.370 | 7,967.6930 |
| AES | 28,049 | 56.872 × 56.980 | 46.872 × 46.980 | 2,202.0466 |
| JPEG | 105,691 | 103.420 × 103.420 | 93.420 × 93.420 | 8,727.2964 |

| Design | Method | Fill count | Fill area (µm²) | Mean LP solve (s) | Mean runtime (s) |
| ----- | ----- | -----: | -----: | -----: | -----: |
| TPU | Density Fill | 455,444 | 1,760.7776 | — | 11.510 |
| TPU | Min-Fill | 39,612 | 162.1680 | 0.110 | 3.177 |
| TPU | Min-Var | 455,315 | 1,755.0512 | 0.161 | 3.275 |
| AES | Density Fill | 127,923 | 607.7712 | — | 2.765 |
| AES | Min-Fill | 16,522 | 73.9504 | 0.103 | 0.961 |
| AES | Min-Var | 128,315 | 603.8000 | 0.184 | 0.994 |
| JPEG | Density Fill | 504,345 | 1,965.2400 | — | 12.128 |
| JPEG | Min-Fill | 43,847 | 179.4416 | 0.103 | 3.100 |
| JPEG | Min-Var | 504,535 | 1,959.3808 | 0.214 | 3.223 |

Runtime measures the fill command only, excluding LEF/DEF loading, result
DEF writing, and subsequent density checks. Each configuration is executed
three times in fresh OpenROAD processes, with all trials run sequentially.
The LP solve and runtime columns report the arithmetic means of those three
measurements.

In these runs, Min-Fill inserts the least fill area. Min-Var uses 0.30–0.65%
less fill area than Density Fill.


## Regression tests

There are a set of regression tests in `./test`. For more information, refer to this [section](../../README.md#regression-tests).

Simply run the following command:

```shell
bazelisk test //openroad/fin/...
```

Run the C++ unit tests alone with:

```shell
bazelisk test //openroad/fin/test:fill_grid_test
```

The default test selection includes `discrete_density_check` and
`continuous_density_check`, which exercise Tcl argument validation and FIN
error IDs. These tests use pass/fail checks and do not have the `manual` tag.

The GCD density regressions (`gcd_discrete_density_check` and
`gcd_continuous_density_check`) use the standard `.ok` log comparison. Their Tcl
scripts also verify that density checking does not change the fill count.

## Authors

The LP-based fill insertion implementation and stagger option were developed
by [Jinoh Cho](https://jinoh-cho.github.io/)
([jinoma@postech.ac.kr](mailto:jinoma@postech.ac.kr)), a Ph.D. Candidate in [CSDL Lab](https://csdl.postech.ac.kr/) (under [Prof. Seokhyeong Kang](https://csdl.postech.ac.kr/bbs/board.php?bo_table=sub3_1)) at
POSTECH (Pohang University of Science and Technology), during his visiting graduate scholar appointment with [UCSD ABKGroup (UCSD VLSI CAD Lab.)](https://vlsicad.ucsd.edu/) at UC San Diego, under the guidance of
[Prof. Andrew B. Kahng](https://vlsicad.ucsd.edu/~abk/).

## References

[\[1\]](https://vlsicad.ucsd.edu/Publications/Journals/j40.pdf) A. B. Kahng, G. Robins, A. Singh, and A. Zelikovsky,
"[Filling Algorithms and Analyses for Layout Density Control](https://vlsicad.ucsd.edu/Publications/Journals/j40.pdf),"
*IEEE Transactions on Computer-Aided Design of Integrated Circuits and Systems
(TCAD)*, vol. 18, no. 4, pp. 445–462, 1999.

[\[2\]](https://www.cs.virginia.edu/~robins/papers/dac2000_camera.pdf) Y. Chen, A. B. Kahng, G. Robins, and A. Zelikovsky,
"[Practical Iterated Fill Synthesis for CMP Uniformity](https://www.cs.virginia.edu/~robins/papers/dac2000_camera.pdf),"
in *Proceedings of the ACM/IEEE Design Automation Conference (DAC)*,
pp. 671–674, 2000.

## License

BSD 3-Clause License. See [LICENSE](../../LICENSE) file.
