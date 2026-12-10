# Provenance of the files in this directory

These files are the full, statistically-replicated WARP Figure 5 analog: a
larger campaign than the quick demonstration in the example's own
`README.md` runs, covering three device geometries (128/256/512
blocks/plane) with multi-seed replication at several points. Each file's
SHA-256 below was verified directly against the copy in this directory.

| File | Contents | SHA-256 |
|---|---|---|
| `warp_figure5_analog_compact.png` / `.pdf` | Panels A-C: the full WAF-vs-`r_HMW` curves at 128 and 256 blocks/plane (panels A, B), and the 512-block paired-difference panel (panel C) | `ced6dd796a724704622c04c6696c3e647b1a8e0e823b0105fbd7ec1699b0f25c` / `0ea33567698c23823d7c56240f1e8b22fbd86a4eda5e3490fd55efb4bd2f1655` |
| `supplementary_512block.png` / `.pdf` | The four 512-block measurement points on their own, without panel C's connecting lines | `70bd21063d9b69faa1c5390cf9adb0c172bdeb6998bdc63e167ced8383385735` / `a7cc15f4162ebdbbc563a053ac3a7357e460cb1e5eca0db6505ab4f47a8dd2c9` |
| `supplementary_512block_table.csv` | The 512-block panel's own values, tabulated | `8a7acc1f00401c15c857d5b3b67bc4a45946a6a647626794f99073d94eebf5e3` |
| `plotted_data.json` | The exact numeric data behind every point in both figures | `5713996f5bda3dcbcd72714f286432e44059247e994ec1a63516cd6d9e545328` |

This campaign was produced by the same simulator binary as every other
example in this repository (`d2f60661ef5159d5bc9f79415dad1227326fa3ad26223afeda9087703e832556`),
rendered from measurements across several independent runs at each of the
eleven `r_HMW` values shown, with four of those values independently
replicated across four seeds (twelve seeds at the 512-block geometry). No
new simulation was run to produce this directory's files — they are an
unmodified copy of that campaign's own output, kept here because the
full per-seed raw result documents it was built from run to tens of
megabytes and are not useful to a reader of this public example; see
`README.md`'s "Reproduction instructions" section for what that means
for reproducing this directory's contents versus the quick demonstration
above it -- in short, this directory's own contents are not independently
reproducible from this repository alone; only the quick demonstration is.
