# WIP32 submission capture correction

WIP31 reached its 32,768-operation cutoff on the three graphics submissions near ten seconds in each save. All six issued. The runtime treated the truncated command fingerprint as an issue failure and discarded the corresponding renderer rows.

WIP32 uses the original prepared recording lengths and traverses to `OP_END` within 512 handles and 16 MiB per submit. The existing event-gated CPU uniform snapshot is hashed incrementally within 8 MiB. The receipt reports declared and scanned command bytes, eligible and hashed CPU bytes, and separate issue and capture limits. Output observations remain attributable after an input budget refusal if queue, app, overlap and fence checks still pass. Exact input comparisons still require complete witnesses.

The protected runner uses the same WIP27 controls and exact WIP31 windows. Launch only through `submission-fixture/check_routes.py --successor --record --scene kokiri` or `--scene field`. Omit `--record` for offline scoring. The new receipt links the retained WIP31 archive and reports selected-window observations separately from route-wide coverage.
