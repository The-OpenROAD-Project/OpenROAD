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
    [-solver_threads threads]
    [-num_threads threads]
    [-min_density density]
    [-max_density density]
    [-min_tile_density density]
    [-max_tile_density density]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-rules` | Required. Specify JSON fill rule file. LP fill currently supports non-OPC rules only. |
| `-objective` | Required. `min_var` maximizes the minimum window density [\[1\]](https://vlsicad.ucsd.edu/Publications/Journals/j40.pdf), rather than minimizing statistical variance; `min_fill` minimizes total fill area [\[2\]](https://www.cs.virginia.edu/~robins/papers/dac2000_camera.pdf).|
| `-window_size` | Required. Side length `w` of the square density window, in microns. Must be finite and positive. |
| `-resolution` | Required. Positive integer `r`: number of tiles along each side of a window. Both the tile side length and window step are `w / r`. |
| `-solver` | Optional. `glop` (default) or `pdlp`, both open-source OR-Tools LP solvers. |
| `-solver_threads` | Optional. Number of CPU threads used by the LP solver (Only for PDLP). |
| `-num_threads` | Optional. Number of CPU threads used for fill processing outside the LP solver.|
| `-min_density` | Optional. Minimum post-fill window density, from `0` to `1`; default `0.20`. |
| `-max_density` | Optional. Maximum post-fill window density, from `0` to `1` and at least the minimum; default `0.70`. |
| `-min_tile_density` | Optional. Minimum post-fill tile density, from `0` to `1`; default `0`.|
| `-max_tile_density` | Optional. Maximum post-fill tile density, from `0` to `1` and at least the tile minimum; default `1`.|


For example, `-window_size 100 -resolution 4` uses 100 × 100 µm windows,
25 × 25 µm tiles, and a 25 µm window step in both directions. Each window
contains exactly 4 × 4 = 16 tiles.

![Window and tile definitions showing a window of side w, tiles of side w/r, and a window step of w/r.](Window%20and%20Tile%20Definitions.png)

The solid outline shows window `k`; the dashed outline shows the next window,
shifted by one tile (`w/r`). Here, `w` is `-window_size` and `r` is `-resolution`.

In general, a window has size `w × w`, a tile has size `(w/r) × (w/r)`,
and the window moves by `w/r` in each direction. Resolution is the number of
tiles per side, there by the total number of tiles in a window is (`r × r`).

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

For large LP problems, consider using `-solver pdlp` instead of -solver glop` and
increasing `-solver_threads` to enable parallel LP solving. To accelerate
fill processing outside the LP solver, increase `-num_threads`. The benefit
of additional threads depends on the design and available CPU resources.

Window density constraints apply to the combined density of multiple tiles
and may allow fill to concentrate in individual tiles. Use `-min_tile_density`
and `-max_tile_density` to control this local concentration.

## Density check commands

These commands measure metal density across the core without modifying the
design. Density is the metal area divided by the window area.

- **Discrete:** Check windows at fixed steps of one tile (`w/r`) in X and Y.
- **Continuous:** Find the minimum and maximum density over all window positions,
  including positions between discrete steps.

![Discrete grid-aligned windows and continuous freely positioned windows.](Discrete%20and%20Continuous.png)

### Discrete density check

Check the fixed window positions against the specified density limits.

```tcl
discrete_density_check
    -window_size size
    -resolution tiles_per_side
    [-layers layer_names]
    [-min_density density]
    [-max_density density]
    [-num_threads threads]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-window_size` | Required. Side length of the square density window, in microns. |
| `-resolution` | Required. Number of tiles along each window side. |
| `-layers` | Optional. Routing layer names; defaults to all routing layers. |
| `-min_density` | Optional. Minimum window density from `0` to `1`; default `0.20`. |
| `-max_density` | Optional. Maximum window density from `0` to `1`, at least the minimum; default `0.70`. |
| `-num_threads` | Optional. Number of threads for density calculation; default `1`. |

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
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-window_size` | Required. Square window side length in microns. |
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

The layer grouping is for convenience. For example in some technologies many layers have similar rules so it is convenient to have a Mx, Cx group.

The configuration format originated in KLayout; `stagger` and `stagger_offset`
are OpenROAD extensions. Legacy fields such as `space_to_outline` are accepted
by the parser but ignored.

## Staggered non-OPC fill

The optional `stagger` setting is the string `"ON"` or `"OFF"`, with `"OFF"`
as the default. Specify `stagger_offset` as two finite, nonnegative distances
**in microns**. Use only positive offsets on
the active axis and zero on the other: `[x, 0]` for X stagger or `[0, y]` for
Y stagger, where `x > 0` and `y > 0`. `"ON"` requires `stagger_offset`.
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
same unfilled DEF for that design and uses the same [json file](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/asap7_fill.json).
LP runs use PDLP with 16 solver threads and 16 fill-processing threads. The method links below
point to separately hosted benchmark scripts and inputs at a fixed commit.
The M2 fill parameters are experimental settings for this comparison.

**Pre-fill density**

All three methods use the same initial layout for each design.

| Design | Minimum (%) | Maximum (%) | Mean (%) | Range (pp) | Below minimum |
| ----- | -----: | -----: | -----: | -----: | -----: |
| TPU | 15.9543 | 16.5655 | 16.2975 | 0.6112 | 16 |
| AES | 14.3955 | 15.7111 | 14.9316 | 1.3156 | 16 |
| JPEG | 16.1367 | 16.9940 | 16.6314 | 0.8572 | 16 |

**Post-fill density**

| Design | Method | Minimum (%) | Maximum (%) | Mean (%) | Range (pp) | Below minimum |
| ----- | ----- | -----: | -----: | -----: | -----: | -----: |
| TPU | [Density Fill](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/tpu_asap7_density_fill.tcl) | 38.3783 | 38.5028 | 38.4282 | 0.1245 | 0 |
| TPU | [Min-Fill](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/tpu_asap7_lp_fill_min_fill.tcl) | 19.9995 | 21.7707 | 20.8798 | 1.7713 | 2 |
| TPU | [Min-Var](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/tpu_asap7_lp_fill_min_var.tcl) | 38.2187 | 38.3399 | 38.2837 | 0.1212 | 0 |
| AES | [Density Fill](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/aes_cipher_top_asap7_density_fill.tcl) | 40.4238 | 41.1415 | 40.6823 | 0.7177 | 0 |
| AES | [Min-Fill](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/aes_cipher_top_asap7_lp_fill_min_fill.tcl) | 19.9975 | 21.8431 | 20.9250 | 1.8456 | 2 |
| AES | [Min-Var](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/aes_cipher_top_asap7_lp_fill_min_var.tcl) | 40.1702 | 40.8119 | 40.4431 | 0.6417 | 0 |
| JPEG | [Density Fill](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/jpeg_encoder_asap7_density_fill.tcl) | 38.5325 | 38.8619 | 38.6406 | 0.3294 | 0 |
| JPEG | [Min-Fill](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/jpeg_encoder_asap7_lp_fill_min_fill.tcl) | 19.9995 | 22.0186 | 20.9941 | 2.0191 | 2 |
| JPEG | [Min-Var](https://github.com/Jinoh-Cho/OpenROAD_Fill/blob/ffe74f4864d072c014545961a62e65620e2757b6/openroad/fin/test/jpeg_encoder_asap7_lp_fill_min_var.tcl) | 38.3666 | 38.6811 | 38.4763 | 0.3146 | 0 |

Range is `maximum - minimum`, in percentage points.

**Design statistics, fill insertion, and runtime**

| Design | Instances | Die size (µm × µm) | Core size (µm × µm) | Core area (µm²) |
| ----- | -----: | -----: | -----: | -----: |
| TPU | 98,472 | 99.154 × 99.370 | 89.154 × 89.370 | 7,967.6930 |
| AES | 28,049 | 56.872 × 56.980 | 46.872 × 46.980 | 2,202.0466 |
| JPEG | 105,691 | 103.420 × 103.420 | 93.420 × 93.420 | 8,727.2964 |

| Design | Method | Fill count | Fill area (µm²) | Mean LP solve (s) | Mean runtime (s) |
| ----- | ----- | -----: | -----: | -----: | -----: |
| TPU | Density Fill | 455,444 | 1,760.7776 | — | 15.388 |
| TPU | Min-Fill | 37,830 | 152.3520 | 0.079 | 4.404 |
| TPU | Min-Var | 434,957 | 1,676.7152 | 0.121 | 4.324 |
| AES | Density Fill | 127,923 | 607.7712 | — | 3.862 |
| AES | Min-Fill | 11,594 | 51.9008 | 0.086 | 1.274 |
| AES | Min-Var | 110,045 | 495.8000 | 0.086 | 1.287 |
| JPEG | Density Fill | 504,345 | 1,965.2400 | — | 14.889 |
| JPEG | Min-Fill | 34,314 | 147.7152 | 0.114 | 4.358 |
| JPEG | Min-Var | 439,897 | 1,706.1232 | 0.211 | 4.014 |

Runtime measures the fill command only, excluding LEF/DEF loading, result
DEF writing, and subsequent density checks. Each configuration is executed
three times in fresh OpenROAD processes, with all trials run sequentially.
The LP solve and runtime columns report the arithmetic means of those three
measurements.

In these runs, Min-Fill inserts the least fill area. Min-Var uses 4.77–18.42%
less fill area than Density Fill while producing a slightly smaller density
range on all three designs.

## Regression tests

There are a set of regression tests in `./test`. For more information, refer to this [section](../../README.md#regression-tests).

Simply run the following command:

```shell
bazelisk test //openroad/fin/...
```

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
