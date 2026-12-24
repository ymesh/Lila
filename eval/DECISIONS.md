# Overnight decisions (autoremesh branch, 2026-11-13)

Scope from Jared: UV reuse items 1-4 from the retopo rebase, plus the remaining Quad Remesh gaps, unattended, on `autoremesh`, decisions mine.

## 1. Flow-oriented UV islands

- Field: Lila's own `retopo::solveCrossField` on the chart's triangles (curvature-aligned, borders and creases as features). It is Surface-based and already exported; the AutoRemesher field would need a full Parameterizer per island for the same direction.
- Turn: per triangle the field direction mapped into UV through the triangle's affine map, folded four ways, area-weighted, like `gridAngle`.
- Flat islands have no flow of their own (the field there is arbitrary and cost 0.3-0.6% pack density in the 200/2000-island benchmark), so an uncreased island needs mean |k1 - k2| times its size of at least 0.25 before its flow counts.
- Order for a fresh or packed island: edge grid (agreement 0.4, unchanged) beats flow; flow needs agreement 0.5 and may cost at most 15% more box area than the smallest box, else the smallest box. Long side along U either way. Quad meshes therefore keep the grid rule; flow acts on triangle meshes and sculpts.
- Measured: pack benchmark densities identical to before; uvAuto on triangulated Mochi 71.86% vs 71.75%, head and quad meshes identical. The gain is texel direction (limbs and panels along U/V), not density.
- `uvOrient mode=flow` and `mode=auto` (the upright rule) added; the Orient UVs action keeps bbox as its default.

## 2. Flow singularities as cones and darts

- `flowCones(chart)`: the singular triangles of the chart's flow (same solver as item 1, no flatness gate), each at its most curved corner off the border, ranked by the angle defect summed over two rings (per-vertex defect reads 0.005 rad on a fine mesh and was useless as a threshold).
- `uvBff coneSource=flow`: cones from the flow instead of the greedy stretch picker; `cones` caps the count, 0 takes every one bending at least 0.05 rad, kept three edges apart. On a pointed cap it lands on the tip and halves area stretch (1.21 -> 0.51), same as the greedy pick there; it needs no repeated scale solves.
- Auto seams darts (`AutoSeamOptions::darts`, flag `darts` on uvAutoSeams/uvAuto): an island over the distortion limit first tries cuts from its +1 flow points (caps) to its border, cheapest by seam cost, up to 4, clustered within 0.15 sqrt(area), total under 35% of the border; kept only when the darted island flattens under the limit, else it splits as before. An island darts once.
- Measured on Mochi and the head (quad and triangulated, 8 runs): seams 10-22% shorter and 2-6 fewer islands where darts apply, but coverage 4-8% lower (notched islands pack looser) and about 3x the time (2-7 s). So darts are off by default and offered as the flag; the default output is unchanged.
- Found while testing: BFF cones only cut along polygon faces, so a chart with no faces gets cones that do nothing. Real charts have faces; only the test helper needed them.

## 3. Flow Unwrap (straight UVs for hard surface and trims)

- New `uvFlowUnwrap` (Flow Unwrap) rather than feeding the AutoRemesher cover into UVs: its integer lattice and cut graph are built for whole closed surfaces, and per island a combed field plus one least-squares solve does the same job without lattice rounding. Per island: the cross field held to the border and creases (soft crease pull at 15 degrees for bevel segments), darts from each singular point to the border (from the singular triangle's most curved corner), the field combed across the cut island with transport over folds, then u and v solved so their gradients follow it at 3D scale.
- Straighten: border and crease edges within 12 degrees (option) of U or V are held to one line by a penalty (1000x) in a second solve.
- Flat islands (all faces within 1 degree of a plane) are projected onto their plane and turned so the border runs along U/V: zero stretch, and round caps no longer need four darts.
- Folds: the folded triangles plus three rings are re-solved by the existing pinned LSCM+SLIM unwrap with the rest held; a repair that moves the held part is dropped. An island still folded or overlapping itself is unwrapped for least stretch instead and counted in `fellBack`, with a note in the result.
- Two bugs found and fixed on the way: combing projected directions across a 90 degree crease (zeroed them; now rotated about the fold), and per-triangle directions projected the vertex field from averaged normals at crease junctions (wrong quarter turns, a 180 degree jump at a cube corner; now transported from each vertex's tangent plane).
- Measured: folded panel exact 2x1 rectangle; cube corner unfolds with one 90 degree dart, area 2.99 of 3; bevelled box 2 islands as clean nets, 0 overlap, mean angle distortion 0.012. Organic meshes (head, Mochi) fall back on about half their islands, reported; Flow Unwrap is for hard surface and trims, Auto UV stays the organic default.
- UI: Flow Unwrap in the UV menu and the Unwrap section's overflow (weekly tool, the section already has 11 entries); BFF Unwrap with Flow Cones in the Conformal split row; Auto Seams with Darts in the Seams split row; option labels "Straighten Within" (deg) and "Cones From" (Stretch, Flow).

## Quad Remesh gaps

- Cylinder fold (flow layout test): a row of cap points beside the rim crease was taken onto it, leaving a quad lying flat along the rim. `freeCreaseFlaps` frees the points of a face under 0.08 h² whose corners are all on features, except the two on its crease edge, and puts them back at their neighbours' mean on the surface. Test passes; angle deviation max 87 -> 49 degrees. Committed 3ff2e1e5.
- CAD corpus (cone, starPrism, combPrism, spiralFace, bentStar, twistedGrid, tent over hausdorff 0.035): not fixed. Found: tips sharper than 45 degrees collapse because both sides of the tip snap to the same lattice direction, and the isotropic pass leaves 10-22 short edges near tips bending sharply without feature flags. Tried and reverted: (a) forcing the two sides of a sector under 60 degrees onto different directions in the cover constraints (cone and tent pass, bentStar 0.07 -> 0.19); (b) the same propagated along the whole straight side (worse everywhere); (c) adding sharp-dihedral iso edges to the feature set (starPrism and twistedGrid better, cone and bentComb worse); (d) moving the nearest line point onto each unclaimed corner (no measurable change). The real fix is corner-aware field constraints: the field itself has to turn at a sharp corner (MIQ-style corner valences), so its singularities and the constraints agree. That is a stage of its own; the tests keep their 0.035 bar rather than being loosened.
- `LILA_CORPUS_ONLY=<name>` runs one corpus case, for this kind of chase.
- Weight proxy joint loop: fixed with `layLoopsOnGuides`, a post-pass for every closed edge loop curve. It traces the closed edge loops (straight through four-edge points) from the twelve points nearest the curve, takes the one lying closest on average (within 0.6 spacings), moves its points onto the curve and back onto the surface, and eases their neighbours a quarter of the way after them. The proxy's middle ring had spiralled on a coarse tube (about 9 points round); now all 189 rig tests pass and the torus loop test still does. Knife imprinting stays as the first step: it gets the flow close, the pass makes the loop exact.
- Density handles: not fixed. Measured on the test sphere: the size field and the isotropic triangles carry the handle (2.9 vs 4.7 asked for 0.5x; 7.7 vs 4.5 for 2x), but the cover's own uvs don't (4.6 vs 4.9). Tried and reverted: curl correction off (2x reaches 1.16 of the 1.25 needed, 0.5x nothing), unit energy weights instead of su*sv (with curl off, 0.5x reaches 0.85 of the 0.8 needed), and turning the flow with the size by the conformal rule n x grad log s (max turn 0.035 rad, no effect). Why: a local density change alters the curvature the layout sees (K - laplacian of log s), so by Gauss-Bonnet the layout needs extra poles round the handle, a ring of 3- and 5-edge pairs at the transition. A smooth field can't supply them. The fix is to prescribe those singularities from the integrated laplacian of log size (the `poles` path, prescribeSingularities, already takes positions), then solve the cover on that field.

## 4. Cage paint: own-fold clearance

- Nothing from the remesher fits the per-point solve, so this item is the gap found while looking: clearance ran only between lows. Each low now also traces its own surface: front faces only (the faces a ray leaves from look away), from a few epsilons out.
- Share: another low keeps 0.9 of the gap as before; across a fold of the same low both sides move into one gap, so each keeps 0.45.
- Measured: new fold test 20.6 cm -> 2.25 cm under the slab, open areas unchanged; benchmark miss rates identical (2.856% / 2.876%), time within noise. Open sheets seen from behind don't clamp (back faces).

# Quad Remesh back on AutoRemesher's own stages (main, 2026-11-14)

Jared's report: at the same settings the result was far worse than AutoRemesher 1.2.0 itself, and the symmetry centre line broke. Measured on the head (neusculpt2), same face count, symmetry off: AutoRemesher 5461 faces, 98 poles; Lila 5399 faces, 128 poles, flat density over the face, no eye loops.

## What was wrong

- The rebase had kept only AutoRemesher's field and cover and replaced the rest: its simplifier and isotropic pass (Lila's own), its curvature sizes (Lila's size field through setFaceScaling), its extraction (integer grid, which failed on the head anyway and fell back). Swapping stages one at a time, Lila's size field did the most damage, then the triangles.
- Symmetry laid out a clipped half with the field passed as guidance, which switches off the singularity simplifier, then welded the cut by distance.
- "Target Quads" in AutoRemesher's UI is half its triangle target, and its quads come out near a third of the number typed, so 16000 there is about 5400 faces. The earlier comparison was never at equal count.

## Decisions

- Vendored the missing upstream stages unchanged (autoremesher.cpp, its IsotropicRemesher wrapper, thirdparty isotropicremesher), linked meshoptimizer. One edit: resample and its helpers are public.
- Stock path: a closed shape with no creases (after Lila's own crease detection on the simplified surface), no pins, feature guides or asked poles runs AutoRemesher's stages as they come. Inside Lila this reproduces the app: 5482 faces, 99 poles on the head.
- Creases are Lila's to find. AutoRemesher's angle test at Lila's default 40 degrees wrecks a sculpt (205 poles, 50 n-gons); at its own 90 it gives 109; off gives 75. The stock stages run with it off and take Lila's feature set, which is empty on that path.
- Symmetry on the stock path: the working triangles are made mirror symmetric with an edge chain on the plane (points within 0.3 of an edge snap onto it, the rest is cut, the half is mirrored), the layout is solved on the closed whole with the chain as feature edges, then the positive half is kept and mirrored. The cut is found by topology (edges the whole had twice and the half has once). A triangle with an edge on the cut, or a corner of the loop with one face, closes up instead of mirroring into a kite or a doublet. Odd faces no longer walk onto the cut.
- Face count: Parameterizer takes a target quad count. It sets the scaling from the scaling field, measures the cover's uv area (one quad per unit), and searches the scaling (up to 3 solves, 5 on small meshes), keeping the closest. Head: 5554 for 5450, 15920 for 16000.
- Lila's size controls on the stock sizes: painted density, joints and handles as a factor; gaps and thin parts as a length limit, fitted from three sizes because the stock sizes span 1/3 to 3 times the mean. The limits' extra quads are counted on top of the target. Parts share the target by area.
- Joint Density default 0.5 -> 0. On the head it cost 25 to 80 poles and rows of triangles; the character presets still set it.
- Joint Pole Avoidance stays on for the stock path: head 84 -> 64 poles, Mochi 132 -> 102.
- Six working triangles per quad, AutoRemesher's own ratio. 3 gave 50 flaws at 16000; 9 and 12 were worse at 5450 (104 and 169 poles) and up to twice as slow.
- cleanSoup's short-edge threshold is relative to the face on the stock path; against the mean edge it collapsed legitimate small quads at the nostrils into triangle fans.
- Open or creased shapes keep Lila's own triangles, features and integer grid: the stock extraction fills a border in or leaves it ragged. Uncreased ones (crease length times edge under 2% of the area) now take the stock sizes there too: open bust 110 -> 88 poles and on count.

## Measured (defaults)

- Head, 5450, symmetry Z: 5554 faces, 2 n-gons, 64 poles, 8 s. AutoRemesher: 5461 faces, 16 non-quads, 98 poles, not symmetric.
- Head, 16000, symmetry Z, adaptivity 0.15: 15920 faces, 6 non-quads, 104 poles, 0 defects, 20 s.
- Mochi, 6000, symmetry X: 5898 faces, 102 poles (last night 106 at 7613 faces).
- Suites retopo, rig, uv, bake pass.

## Left

- At 16000 with adaptivity 0.25 a pinch at the nostril crease (thin quads converging) comes from the stock layout itself.
- Pairing odd faces adds about 1.5 poles per face it removes; a few triangles or pentagons remain.
- Density handles test still parked: the factor reaches the cover but the layout evens it out.
- Corpus (parked): cone now passes, pipe now fails (hausdorff 0.048); starPrism, combPrism, spiralFace, bentStar, twistedGrid, tent as before.
- Open sculpts and creased shapes are still on the old triangles and extraction.

# Quad Remesh follow-up: open meshes, pinch, pure quads, middle groove (main, 2026-11-14)

- Open meshes take the stock stages: each border loop of the working triangles is capped (a fan to its centre, remeshed by AutoRemesher's isotropic pass with the loop left whole), the border edges are feature edges so the layout runs a loop along them, and the quads on the caps are dropped. The working border is evened out first (12 passes along the loop): a border left by deleting faces is a sawtooth and the layout turned at every tooth. Cap faces are left out of the curvature sizing (setUnsizedFaces). Caps over 30% of the surface (a sheet) keep Lila's own path. Open bust 110 -> 84 poles, all quads; open Mochi torso 77 -> 44.
- Nostril pinch: the stock scaling field jumps from triangle to triangle and its anisotropy stretches quads 2.3 to 1 along a crease. Three smoothing passes over the field and a 1.5 to 1 cap: over five cases poles 369 -> 325, and at 16000 with adaptivity 0.25, 148 poles and 30 flaws -> 86 and none. Either change alone did less.
- Pure quads: the odd-face pairing searched breadth first, so paths wandered and left a pole pair at every turn (+50 poles for 8 faces at 16000). Now cheapest first with a turn costing four steps: an odd face carried along one row leaves nothing behind. Three rounds, each allowing less square quads. All five reference cases come out all quads; 16000 at 0.25: 136 poles -> 94.
- Two faces back to back on the same four points (left by pairing two pentagons side by side) are dropped.
- Thin-part limit fitted at 0.85 of the ask: with quads stretching less, the layout rounded 12 round an arm down to 10. Costs Mochi faces (6778 for 6000 before the count fit).
- Creased shapes compared with AutoRemesher 1.2.0 itself (sharp edge 90) on the corpus: Lila's own path is far ahead (cube 8 irregular points vs 76, cylinder 12 vs 58, bevelCube 52 vs 65, no non-quads vs 6 to 22). Only starPrism is behind (71 vs 58). Nothing ported.
- Mochi's hands: surface coverage equal to AutoRemesher's (max 1.07 vs 0.94 of a unit on a 180 unit figure, both at sampling noise).
- Middle Smoothing (flag middleSmoothing, 0 to 1, default 0, enabled only with symmetry): fills a groove along the middle loop. Averaging across the middle only (neighbours a ring nearer and further, six rings), and only straight outwards. Taubin kept the groove; plain smoothing softened the profile; inward moves flattened the nose; sliding along the surface squashed the lips.
- A test's corpus sources are dumped with LILA_RETOPO_DUMP (corpus_source_*), for running other remeshers on them.

Measured, defaults, count tolerance 0: head 5450 Z 5786 faces all quads 52 poles 9 s; head 5450 off 5436, 85; Mochi 6000 X 6778, 120; head 16000 Z adaptivity 0.15 16780, 88, 22 s; at 0.25 16276, 94. Suites retopo, rig, uv, bake pass.

# Quad Remesh follow-up 2: creased symmetry, pole reach, sharp corners, sheets (main, 2026-11-14)

- Mochi's poles: the thin-part limit at 0.85 of the ask was the cost. At 0.92 the test still holds (12 round the arm) and Mochi is back at 102 poles. Without the limit Mochi has 130, so the limit earns its place there.
- Pole pairs cancel across 12 faces, twice the stock 6. Totals over the five reference cases by reach: 6: 445, 12: 380, 16: 399, 24: 324, 48: 236. At 24 the unsymmetric head folds (12 flaws) and Mochi drifts off the surface (0.48 against 0.25); at 48 the nose flattens and holes open. 12 has no folds and the same distances as 6. Head with symmetry off: 85 -> 68 poles.
- Creased or open-sheet shapes with symmetry are laid out whole too (Lila's own triangles mirrored, the cut held as a chain), not as a half with the field as guidance, which switched the singularity simplifier off. Flat-based bust (a creased organic): 58 -> 56 poles and 5972 faces for 5450 instead of 6202. The size choice (stock or own) is made on the half, before the chain would count as a crease.
- Middle Smoothing acts only where the rows meet the middle in a V (8 degrees none, 25 full), so a groove the faces are fine enough to follow round (the philtrum, the nostril base) is left. Checked at 1.0: chest filled, nose and lips as at 0.
- Sharp corners: where two feature edges meet at under 45 degrees with no third, the field is turned through the corner's fan (the long way, a quarter turn short of the corner's angle) and the two sides are held to the lattice direction each is nearer (Parameterizer field overrides and forced corners). Crease detection no longer drops one of two creases meeting alone at a point. Tent: hausdorff 0.041 -> under 0.035 and 31 -> 10 irregular points; bentStar 0.148 -> 0.110. Not at prism tips, where a third crease runs down the side: turned there, starPrism went 71 -> 106 irregular. Not with edge loop curves: where one crosses a border at a slant the sector is no corner, and the weight proxy's joint loops broke.
- Sheets: tried closing a sheet with a back (a copy a quarter edge behind, joined at the border) so the stock layout applies. Worse everywhere on the corpus (spiralFace 17 faces, slivers 14, hemisphere and tent borders off by 11 and 38). Removed; sheets keep Lila's own path.
- Why the star prism still fails: its tips are in the working triangles with both creases now, but the layout near them folds (264 flipped triangles in the cover) and the grid extraction drops the tip quads; the result misses the tips by one to two quads.

Measured, defaults, count tolerance 0: head 5450 Z 6026 faces all quads 48 poles; off 5502, 68; Mochi 6000 X 6216, 102; head 16000 Z at adaptivity 0.15 15898, 78; at 0.25 16106, 84; open bust 4232, 74; flat-based bust Z 5972, 56; off 5725, 148. Suites retopo, rig, bake pass; uv fails on another session's uncommitted src/uv edits.

# Quad Remesh follow-up 3: open count, curves beside corners, grid holes, prism tips (main, 2026-11-14)

- Open-mesh count: the count search in Parameterizer::parameterize leaves the unsized faces (the caps) out of its first estimate, its measured cover area and the size-limit correction, so the target is the quads that are kept. The capShare area estimate is gone. Open bust, 5450, symmetry Z: 4232 -> 5936 faces (the closed head gives 6026 for the same ask), 74 -> 68 poles; symmetry off 5470 faces, 99 poles; open head 5430, 16 poles; open torso 2977 for 3000.
- Edge loop curves beside sharp corners: the edges imprintGuides adds are kept as segments (Work::guideSegs), and a working edge with both ends and its middle on them is a curve edge (guideEdges, mirrored for a whole layout). turnSharpCorners counts and stops only at crease and border edges, and the blanket skip with featureGuides is gone. Checked on the weight proxy test: with the tagging switched off the joint loop check fails (2 and 3 loops of 4), with it on all 10 cases pass and nothing is turned at the proxies. A unit test on the tent with a slanted curve was dropped: at that size the tent's imprint is undone on the first attempt and the tips don't tell turned from unturned.
- Creased meshes with symmetry off (flat_bust.obj, 148 poles against 56 with Z). Where: the head (face, ears, neck), not the base rim: 12 of 148 within a quad of the crease. Part of the gap is luck: over 5200, 5450 and 5700 asked, off gives 128, 142, 121 and Z gives 91, 56, 65. AutoRemesher 1.2.0 itself on it: about 72 poles on the head and 634 irregular points round the base, which it wrecks.
- Stage swaps on it, symmetry off, own triangles throughout: Lila's sizes and the integer grid 148; AutoRemesher's extraction 101 (3 flaws, a triangle and an n-gon); the stock sizes 92 and with AutoRemesher's extraction 83 (7 flaws). The cover has 53 singular points and the raw grid 166 irregular: the grid adds them closing 35 holes (344 hole edges) left by folds in the cover.
- The stock-sizes number was an accident. On Lila's own triangles the stock curvature measure saturates: a few needle triangles blow up its mean and nearly every face lands on the 3x clamp, so 92 was a flat size field. With the mean made robust (capped at the 98th percentile) the stock sizes really apply and the result is worse: 1069 flipped cover triangles, 210 poles, or a retry at four times the faces. Reverted. A crease-aware version of the measure (normals on a bent feature edge left out) changed nothing with symmetry off and made Z worse (68 -> 161 with stock sizes forced). Reverted.
- AutoRemesher's own triangles for a creased shape: its isotropic pass crumples the flat base (sliver triangles; points 0.7 off the plane, sharp edges all over it) and leaves no edge chain along the rim to hold, with or without Lila's refine step first. The head part came out with about 44 to 53 poles that way, so the stock stages are the better layout for the organic part, but the rim is lost (89 poles round the base). Not kept. A lead: treat a flat region bounded by a closed crease loop as a cap that is kept (the open-mesh path already builds such caps and holds their loop).
- Fixed stage, the extraction: the grid's holes are closed by the fill that leaves the fewest irregular points instead of the squarest ladder. Candidates per hole: a block of quads when the hole has four corners and opposite sides alike; a block at each corner round one pole for three, five or six corners (spoke lengths solved from the side lengths); a ladder at every offset, with the triangle of an odd loop tried off every point. A pole weighs half a unit of unsquareness (weighed at 1 or more the fills that save a pole fold: 2 to 4 flaws on the flat bust). Two faces or six and more round a loop point count as four poles.
- Result of the hole fill: flat bust off 148 -> 142 poles, no flaws (Z unchanged at 56: same fills). Corpus: pipe 4 irregular, a flipped face and hausdorff 0.048 -> 0 irregular and passing; cylinder 12 -> 8 irregular; every other case identical. Most of the flat bust's holes are ragged (points with one face, loops of 20 and more), which no patch fits; the folds in the cover are the cause and are still there.
- Prism tips (starPrism, 71 irregular, hausdorff 0.078 at 888 faces). The premise was off: Surface::detectFeatures drops one of the two cap creases at a three-crease tip (the fork filter keeps both only when they meet alone), so the working triangles have 14 three-edge corners (the inner ones) and no sharp sector at any tip. Tried, each behind a switch, all reverted:
  - Both creases kept and the cap sector turned (one triangle per sector): 997 faces, 106 irregular, hausdorff 0.087.
  - The same with each sharp sector split into three wedges first: the turn takes (42 triangles) but the cover folds more (1217 of 3434 triangles in one attempt), the retries end at 3689 faces, 125 irregular.
  - Splitting alone, or allowing three-crease corners alone, without keeping the crease: no change, there is no sharp sector to find.
  - Not on the list: after extraction, moving the nearest result point onto every crease corner and crease stretch the result misses by 0.3 of a quad. starPrism passes the bar (hausdorff under 0.035, mean distance 0.118 -> 0.046) with the same 71 irregular, but 80 to 440 points move and the tips come out serrated: the wall points are pulled to the vertical crease one by one. Corners only: the top and bottom of each tip are reached and the wall between stays cut off, a forked tip, hausdorff unchanged.
- Why the tips fail, as far as this got: with both sides of a 25 degree sector held as feature edges the field takes them for the same direction, so two lines of one family meet at the tip and the cover collapses towards it; turned at the tip only, the rest of the spike is still laid out the other way and a pole pair sits at the tip. A fix has to give the whole spike one reading (rungs across it, the tip a triangle), in the field or as a patch laid over the spike after extraction, not at the tip's fan.

Measured, defaults, count tolerance 0: head 5450 Z 6026 faces all quads 48 poles; off 5502, 68; Mochi 6000 X 6216, 102; head 16000 Z at adaptivity 0.15 15898, 78; at 0.25 16106, 84 (all as before: the stock path is untouched but for the open count). Open bust Z 5936, 68 (4 flaws); off 5470, 99 (1 flaw). Flat-based bust Z 5972, 56; off 5731, 142.
Suites retopo, rig, uv, bake pass (uv passes again).

# Quad Remesh follow-up 4: flat faces as kept caps, border flaps, flat faces closed, curve notes (main, 2026-11-14)

- Edge loop curves that can't be cut in: imprintGuides counts the guides whose cut is undone (it would open the mesh) or that give under two points, and the result carries a note ("N of M edge loop curves couldn't be cut into the surface"). A finer retry now keeps its own notes and puts the made-finer note in front; it used to replace them all.
- A smooth body with flat faces (flat_bust: a sculpt cut flat at the base) takes the stock stages. withoutFlatFaces splits the simplified surface at its creases: one part must hold 70% of the area (the body), every crease must have the body on one side and a face on the other, and each face must be flat within a tenth of a quad and a disc. The body's source triangles (those nearest the simplified body) go through AutoRemesher's isotropic pass as an open shape; capBorders caps its loops, and a loop that isn't along the source's own border gives a kept cap: not evened out, laid out, counted and kept, with its rim a held edge loop. With symmetry the caps go on before the surface is made symmetric, so the chain on the plane crosses them.
- Parameterizer: unsized faces (neutral size, normals left alone) and uncounted faces (off the target count) are separate sets. A dropped cap is both, a kept cap only unsized, so the rim's bend isn't read as curvature.
- Tolerated on the way: stray sharp edges on the body (under the 2% crease measure) are dropped as creases; an edge the simplifier leaves with three triangles is no crease (it used to send any shape that had one to the own path), and a face holding one skips the disc count.
- Body from the simplified triangles instead of the source's: more poles (off 94/92/110 over 5200/5450/5700 against 79/94/90) and a knot of folded micro-faces in each ear at every count. From the source the ear knot shows only at 16000.
- Fallback: when the kept-cap result has more than 3 flaws, the shape is laid out as a creased shape as well and the cleaner one kept, with a note saying so and both flaw counts. Seen at 5700 off (34 folds along the rim at the shoulder tips, where the lattice crosses the rim; own path 3) and at 16000 (19 and 26 folds in the ears and nostrils; own path 0, but 202 and 126 poles against 101 and 100).
- Flat bust, poles over 5200/5450/5700 asked. Symmetry off: own path 128/142/121, kept caps 79/94/90 (5700 falls back to the own path's 121 for its folds). Symmetry Z: own path 91/56/65, kept caps 78/80/44. So Z is a tie on average and worse at the one count the reference number was taken at (5450: 56 -> 80, 4 triangles left); off is clearly better. Face counts land nearer the ask (5462 and 5792 for 5450 against 5972 and 5731).
- Corpus unchanged by the kept caps: no corpus shape passes withoutFlatFaces (a cube's largest face is a sixth of it; the cylinder's and cone's sides are under 70%).
- Border flaps: a cap quad straddling the border has its two outer points taken onto the border with the rest and is left as a flat quad hung on the border by one edge (all four points on the border, two of valence 2). dropBorderFlaps removes those after the refine. Open bust: 4 flaws -> 0 (Z, 5934 faces, 68 poles) and 1 -> 0 (off, 5469, 99). Tried first at the cap filter (a face with two points out on the cap): it also dropped real border quads wherever the evened border lies outside the source's, the torso went 37 -> 54 irregular. Reverted.
- Faces with no area after the refine: points taken onto the same spot of a crease are welded, and a quad squashed onto a line (two opposite corners within a quarter quad, between the other two) is removed with those corners welded (closeFlatFaces). combPrism passes; bentStar loses its degenerate face (hausdorff 0.110 still fails).

Looked at and left:

- Tent: the flipped faces are at its 37 degree border corners. The raw grid there is not a fan: the turn takes and the corner is laid out sheared, with strips 0.2 wide against 1.7 long stacked along one side, which the short-edge collapse then crumples (valence 7, the tip 5 short). Needs the strips merged as the corner narrows, not a fill.
- spiralFace: the working triangles cover the whole strip but the grid's quads stop 1.5 turns short of the inner end at every size (2497 faces at the finest). The strip is two quads wide, so one fold across it cuts the layout; the cover gives no lattice lines over that stretch. Counted as flaws (uncovered), so it warns.
- twistedGrid: the four corners of the sheet are cut off diagonally (10 units, the hausdorff) and the layout follows the facets of the noise (9 poles on a square sheet). Both are the sheet path, as before.
- Torso (open, 3000): 5 folds in a patch of small quads round a small border loop; not chased.
- Prism tips, cover folds on the own path, density handles: nothing new beyond follow-up 3.

Measured, defaults, count tolerance 0: head 5450 Z 6026 faces all quads 48 poles; off 5502, 68; Mochi 6000 X 6216, 102; head 16000 Z at adaptivity 0.15 15898, 78; at 0.25 16106, 84 (unchanged). Open bust Z 5934, 68, no flaws; off 5469, 99, no flaws. Flat-based bust Z 5462, 80 (4 triangles); off 5792, 94, all quads. Corpus: combPrism and pipe pass; starPrism, bentStar, spiralFace, twistedGrid, tent still fail. Suites retopo, rig, uv, bake pass.

# Quad Remesh follow-up 5: border corners, gaps across strips, sharp tips; the corpus passes (main, 2026-11-14)

- Border corners of a sheet: the grid drops the part cells at a corner its lines don't quite meet in, and no result point is within snapping reach of the corner. reachBorderCorners takes the nearest border point onto each border corner the result misses by over 0.3 of a quad, from up to 6 quads away (a sharp tip is cut by one chord, so the chord's end is the right point however far). twistedGrid and bentStar pass. At 10 quads a thin strip takes points from its next turn (spiralFace, a border point 8.5 off).
- Gaps across a strip (spiralFace): the grid did trace the inner turns. A gap cut right across the strip, or a notch in the border, leaves hole chains that start and end on the source's border, not loops; fillGridHoles took that for failure and the whole grid result went to the library's extraction, which lost 1.5 turns. Now each chain end goes on to the nearest chain start along the border (their chord's middle within 0.25 of a quad plus 0.3 of its length of the border, which a chord across the strip isn't; a chain under four points never to its own start), and the closed loop is filled like any hole, its border points rated whole at two faces. A chain nothing closes stays a gap if every point of it is within a quad of the border (the border snap takes it), else the old fallback. A bridged loop with next to no area is the border itself and is left.
- Result: spiralFace passes with no irregular points (1232 faces), tent passes (its corner strips are no longer crumpled by the fallback), holeFace 3 -> 1 irregular with its worst angle 90 -> 20 degrees. With gaps left open at any depth bentComb and bentStar came out with border points 5.4 and 3.2 off the source's border; hence the one-quad limit.
- Sharp tips (starPrism). The cover collapses at a tip whatever is done at the tip: with both cap creases kept 452 of 2844 triangles flip, turned as well 264 to 463. An integer grid can't lay rungs across a spike (the tip would need two values of one coordinate), so the tip is taken out of the layout. clipSharpTips: where three or more creases meet and two bound a sector under 45 degrees, the surface is cut by the plane across the sector's bisector where the sector is one quad wide (at most six quads from the tip), taking off what is joined to the tip on its side. The rim of the cut is a border to the layout. Not with symmetry, pins, an open shape, or a cut that would take over a quarter of the surface. The creases and the projection surface are taken before the cut.
- closeTips, after the refine (before it a rim wanders along the tip's creases and its rungs fold flat): faces the extraction laid over a cut are removed; rim points on one spot are welded; a rim is matched by the cut's own points (plane and radius alone pass through the next tip's rim); a notch of up to four points beside the rim is closed with one face. Each rim point then runs to its end on the tip's crease across the tip (a prism's edge between its two corners; the tip itself when there is none), ends within 0.4 of a quad being one, in rings a quad apart. Where the two walls have different row counts the extra end joins the other wall's last face. Two rim edges with one end close with one quad when they lie in one face of the shape.
- starPrism: cover flips 395 to 810 -> 6 to 50; 888 faces, 71 irregular, hausdorff 0.078 -> 1166 faces, 71 irregular, mean distance 0.118 -> 0.035, passing, tips sharp. (622 faces and 37 irregular in the runs where the first attempt's rims all closed; the count fit then asks for fewer and keeps what is cleaner.) 30 triangles remain at the tips.
- The corpus test passes whole (29 cases) and is no longer marked may_fail.
- Tried and reverted: letting the hole fill take two holes touching at a point (each way on from the point goes to the other fan's hole edge, a hole touching itself split into rounds). The star prism still has a hole too long to fill, and the cone, whose grid result is then kept, misses its tip (hausdorff 0.039). The library's extraction stays the fallback for those.

Still open: own-path cover folds on organics (flat bust fallback), density handles (parked test), open torso's 5 folds round a small border loop, tips on symmetric or open shapes, the triangles left at tips.

Measured, defaults, count tolerance 0: head 5450 Z 6026 faces all quads 48 poles; off 5502, 68; Mochi 6000 X 6216, 102; head 16000 Z at adaptivity 0.15 15898, 78; at 0.25 16106, 84. Open bust Z 5934, 68; off 5469, 99. Flat-based bust Z 5462, 80; off 5792, 94. Suites retopo, rig, uv, bake pass.

# Quad Remesh follow-up 6: own-path folds found and fixed, both layouts for flat-faced bodies, density handles (main, 2026-11-14)

- Regression from follow-up 5, fixed first: clipSharpTips took any three edges bending over the sharp angle for a tip, so on the flat bust's own path it cut three pieces off the sculpt (86688 -> 61302 triangles, 162 flaws, three finer retries, 130 s). A tip's two sides now have to run on as creases, each next edge within 37 degrees of the last, as far as the cut, and be half a quad apart there. Flat bust back to 142 poles and no flaws; starPrism still has its 7 tips cut.
- Own-path cover folds (flat_bust, no kept caps, symmetry off, 461 of 35144 flipped). Where: half of them in one groove under each ear's helix (0.4 wide, quads 0.5 asked), the rest at the back of the neck and a few crease-like spots. What they share: working triangles far smaller than the rest (median area 0.022 against 0.28) at the bottom of detail narrower than a quad.
- Ruled out by measurement, flipped triangles and poles over 5200/5450/5700: size growth 0.3 -> 0.15 (255 flipped, but 8200 faces), aspect cap 1.5 (278 to 394), pole reach 12 (386 to 548, 44 flaws at 5450), smoothing the curvature multiplier 10/40/150 passes (124 to 332), finer triangles at 1.6 and 2.2 per quad edge (665 to 1604, more poles).
- The cause, two parts. Flat sizes on triangles a quad long: 3 to 5 flipped, 36 to 42 poles. Flat sizes on uniform triangles 2.2 times finer: 36 to 74 flipped, 78 to 104 poles. So triangles finer than the quads let the flow follow detail no quad can, and it turns there. And the two size fields disagree: the triangles are sized by one curvature measure (down to 0.35) and the quads by another, with the gap and thin-part limits applied to each in turn, so the quads asked in the ear groove were 0.2 on triangles of 0.2, and over the whole bust the triangles were 0.65 of the quads at the median and 0.24 at the 5th percentile.
- Fix, for sculpted shapes on the own path: (a) sizeTrianglesByQuads remeshes the working triangles a second time to the quads' own sizes; (b) the quads' curvature multiplier stops at 0.5 instead of 0.3; (c) the thin-part limit stops at half the size it is given instead of a quarter. Poles over the three counts: none 124/142/121; (a) 101/112/120; (a)+(c) 99/90/84; (a)+(b) without limits 59/58/84; all three 72/64/62 with 28 to 53 flipped. Without (a) the other two give 102/84/77 and 41 flaws at 5450.
- Sculpted is measured, not assumed: doublyCurvedShare is the share of the surface with a curvature radius under twice the shape's size and neither principal curvature next to nothing beside the other. Over 0.4 is a sculpt. Flat bust 0.51 to 0.57 from 2000 to 16000 faces; the corpus shapes 0 to 0.25 and one at 0.74. Modelled shapes keep the old behaviour: with the second pass combPrism went to 62 irregular and hausdorff 0.1 (its thin teeth need the finer triangles), with the 0.5 floor the cylinder went 8 -> 16 irregular and the cone failed, and the thin-part test (12 round an arm) needs the quarter floor on the stock path.
- A sculpt with any crease keeps Lila's own sizes: the crease measure is against a tenth of the usual length for it. At 16000 the flat bust's rim fell under the 2% rule and took the stock sizes on Lila's triangles: 202 poles; with the second pass on those sizes 332 and 76 flaws; own sizes 139 and 15 flaws.
- A body with flat faces is laid out both ways (kept caps on the stock stages, and as a creased shape) and one result kept: clearly fewer flaws (over 3 apart) decide, else fewer poles. This answers the z question: neither path wins at every count, and the better of the two beats either alone. It doubles the time for such shapes (16 s -> 33 s at 5450). The note says which was kept and both counts.
- Fold measure: a face counted as folded when it faced against the source under its centre. Now it also has to face against the source under half its corners. The 13 folds per ear at 16000 on the kept-cap path were faces across the bottom of the ear groove, their centres in the air nearest either wall; not folds. 26 -> 4 (z) and 19 -> 15 (off) at 16000. The gap and thin-part limits are not the cause there: 14 to 16 folds with both off.
- Left at 16000: a knot of micro-faces (edges 0.05 to 0.14 beside faces of 1.0) at the back of the neck either side (-31.4, 74.3, +-7.4), 11 folds with symmetry off, on both paths. Rows pinched together; needs the thin rows collapsed end to end, not an edge collapse (a threshold that catches these also catches the nostrils' legitimate small quads).
- Left at 5700 off: the kept-cap layout still crosses the rim at the shoulder tips (34 flaws, 12 real folds). Not repaired; the creased layout is kept there (62 poles, no flaws).
- Side by side at 5450 off (out/cmp_fb_off.png, cmp_fb_off_f.png): the creased layout is cleaner on the face and more even; its rows run a little diagonal across the back of the skull where the kept-cap one is square to it, and its density varies less (the 0.5 floor).
- Open torso, tried and reverted: its small border loops are slots 14 long and under a quad wide, not holes smaller than a quad. Capping them without holding the loop (loops round less than 4 quads of area) gave flaws 0/5/1 -> 3/1/0 over 2800/3000/3200 but poles 43/37/49 -> 58/48/59. Not kept.
- Sharp tips with symmetry, tried and reverted: with the cut allowed on a symmetric shape (an axis-aligned 7-point star prism, out/star_sym.obj, symmetry x) the three tips off the plane are cut and two are built back; the third's rim comes out joined to its neighbour's in one loop of 36 points and is left blunt, 14.8 off against 9.7 with no cut, 44 triangles. With symmetry z every tip lies on the plane and none is cut (13.5 off). The same shape with symmetry off builds 7 of 7 (2.5 off). Not kept; the rims merging near the plane is the thing to find.
- starPrism's count: the grid's hole fill fails on two holes touching at a point (check 1), before any length limit, and the grid's border has components of up to 59 edges at 463 faces. Filling that is no layout. The cause is still the cover on the prism (25 to 72 flipped). Not changed. The triangles at tips: a 25 degree sector closes with one triangle per cap at best, so 14 is the floor for 7 tips against 30 now.
- Density handles. A layout changes its face size only round poles: with none near, the cover evens a handle's size out again (measured: 0.92 and 1.16 of the far edge length for scales 0.5 and 2). Four poles on an inner ring and four of the other kind on a ring at 0.9 of the handle's radius scale the faces between by the ratio of the radii, so the inner ring sits at the outer radius times the scale (or one over it): valence 3 inside and 5 outside for smaller faces.
- First built as asked poles (the layout's own poles from findPoles plus the rings, through the prescribed-pole path). The test passed, but that path replaces the flow with Lila's own cross-field solve: the head with one handle on the face went 82 -> 257 poles (360 and a finer retry with symmetry off). Dropped.
- Built: turnFlowRoundHandles. The layout's own flow is solved first, poles cancelled as usual; then each triangle's direction is turned by a quarter of the angle each inner and outer pole pair is seen under, in the handle's tangent plane. That is a quarter turn across the stretch between the pair, which a cross field can't see, so the pair appears in the field and nothing else changes; the turn fades out past 1.3 radii and on faces turned away. The cover then keeps the flow as given. With a whole symmetric layout a handle off the plane acts on its mirror image too, and the spokes are diagonal to the plane so a handle on it stays symmetric.
- Result: sphere test 0.67 of the far edge length at scale 0.5 and 1.77 at scale 2 (bars 0.8 and 1.25), unparked. Head 5450 with a handle on the face (radius 20, scale 0.5): symmetry z 5536 faces, 76 poles, no flaws (82 poles with the handle's sizes alone); off 5508, 100 (78). Render in out/dh_cmp.png.

Measured, defaults, count tolerance 0: head 5450 Z 6026 faces all quads 48 poles; off 5502, 68; Mochi 6000 X 6216, 102; head 16000 Z at adaptivity 0.15 15898, 78; at 0.25 16106, 84; open bust Z 5934, 68; off 5469, 99 (all unchanged). Flat-based bust at 5450: Z 5800 faces all quads 68 poles (was 5462, 80, 4 triangles); off 5821 all quads 64 (was 5792, 94). Its poles over 5200/5450/5700/16000: off 72/64/62/101 (was 79/94/121/202), Z 78/68/44/100 (was 78/80/44/126). Suites retopo, rig, uv, bake pass.

Still open: the neck knot at 16000; the kept-cap layout crossing the rim at 5700; open torso's slots; tips with symmetry, on open shapes and with two creases; starPrism's count and tip triangles.

# Quad Remesh: hard surface holds its creases (main, 2026-12-14)

Rob's report (GitHub #13): rims of holes, bosses and discs came out rounded. Measured with a crease-held share (crease samples with a result edge along them within 8% of an edge): stepped disc 27%, short wide cylinder 0.7%, drilled box 94%, transmission 11%.

## What was wrong

- Not the crease constraints themselves: with adaptivity 0 the disc and short cylinder hold 100%. Two other faults.
- Rounding: the vendored MixedIntegerLeastSquares rounded every integer variable at once after one continuous solve. On a drilled plate (40 five-edge poles round the holes) that folded the cover (112 flipped triangles at even sizes), the integer grid couldn't close, and the library's extraction, which ignores creases, rounded every edge, the box's straight ones too (10% held).
- Sizes: a crease shares one spacing along it between both sides, so a size jump or steep change across a crease loop (flat cap 3x coarser than a curved wall) can't be laid out. The short cylinder's wall flipped 3600 of its triangles and only a quarter of the quads asked for were laid. Capping the size range and slowing growth only moved the failure around (chaotic case to case).

## Decisions

- New Work::hardSurface: closed, not organic, and under 20% curved both ways or creased length times quad size over 5% of the area. Transmission 30x, plain cylinder 3.5x, female body 1.6x (it is 35% curved, so the curved test alone also leaves it out). Everything below runs only there; head, head 8000, head adaptivity 0, Mochi 6000 and female body 4000 are byte-identical in metrics with it on and off. LILA_QR_NO_HARD_SURFACE=1 turns it off.
- Gradual rounding (CoverConstraints::roundingFraction, MixedIntegerLeastSquares::setRoundingFraction): each pass rounds the 20% of free integers closest to whole, re-solving between. Drilled box at even sizes 112 flips -> 6, 10% -> 87% held. 0.4 per pass lost the drilled box at 1500 (84%). Costs up to twice the cover time on large parts. LILA_QR_ROUND sets the fraction (0 off).
- Sizes evened when the grid can't close: the cover is solved again with every face at the area-weighted geometric mean size before falling back to the library's extraction. A middle step at half the spread rarely closed (3 of 3 short cylinder and disc runs went on to even), so it was dropped. LILA_QR_NO_FLATTEN=1 skips.
- Crease sizes (fitCreaseLoops): a closed crease loop gets at least edgesAround quads round it, a crease run from corner to corner at least one quad along it; then the growth limit. Transmission 14% -> 20% at 6000. LILA_QR_NO_LOOP_SIZES=1 skips.
- Only closed shapes: gradual rounding made the corpus' open spiralFace sheet come out coarser with a stray point (hausdorff 0.0363 over the 0.035 bar).
- Tried and dropped: moving field poles within 1.25 quads of a crease out to 2 (LCQRemesh's rim clearance, prescribed through prescribeSingularities). Moved 24 of 48 poles on the drilled box, flips unchanged, transmission and drilled box slightly worse. On the drilled box Lila's shell total read -31 where the AutoRemesher field had -32, so the prescription was refused on 2 of 3 runs.

## Measured (Hard Surface preset, symmetry off)

- 1500 faces, held before -> after: short cylinder 0.7% -> 100%, stepped disc 27% -> 99%, tall cylinder 100% -> 100%, drilled box 94% -> 97%. At 4000: 23/30/2/78% -> 100/100/100/100%, run times about the same.
- Transmission 6000: 11% -> 20% (70-110 degree creases 14.5% -> 26%). 20000: 29.5% at 28222 faces; before 38% but at 66269 faces (the finer retries overshot).
- New test "hard surface keeps closed crease loops with no corners as edge loops" (short cylinder, stepped disc): fails without the change, passes with it. Suite retopo passes.

## Left

- The transmission's bolts (about 1 unit at a 0.7 quad size) and toothed rings hold little at 6000: their creases are finer than the quads. Its thin washer (0.1 thick) and toothed ring still fold even at even sizes.
- Narrow faces between two creases (chamfers, rib tops) closer than a quad: two integer isolines can't fit. Needs anisotropic sizes across such strips or dropping the weaker crease.
- Facet edges of coarse cylinders (30-45 degrees) count as creases at the preset's 30 degrees. Tried on the transmission: sharpAngle 50 holds 22% (70-110 degree creases 28%), 70 holds 16%; the preset's 30 stays.
- Tried and dropped: holding a narrow face between two creases to one quad across (twice the distance from its middle to the nearer crease). It touched only 23-90 points on the transmission: 21% held with strips over 0.6 quads, 13% over 0.3. Narrow strips aren't what loses its creases.
- Per part, the transmission's losses are its bolts (about 430 crease edges on a part 1 unit across) and toothed rings: at 6000 faces the quad is 0.7 units. Holding them needs a higher Target Faces or a per-part budget that gives small detailed parts more (the shelved per-part budget made large parts worse).

# Quad Remesh: hard-surface assemblies part by part, paired-quad fallback (main, 2026-12-16)

Not acceptable yet (Jared, 2026-12-16): shipped for the release only. Rob's transmission at 6000 comes out whole but holds 18.7% of its creases, takes 290-400 s (was about 130) and gives 7517 faces.

- Part by part: a hard-surface assembly (more than one connected part) is remeshed one part at a time (remeshParts), faces shared by area with at least 24 per part. Together, close and thin parts' working triangles landed on each other's surfaces: tears, missing parts. LILA_QR_WHOLE=1 keeps it whole.
- Paired quads (quadPairRemesh, after Blossom-Quad, Remacle et al. 2012): isotropic triangles about three quads across with creases as edges, paired into quads across soft edges squarest first, every face split once. All quads, creases kept; flow less regular. Used when a hard-surface part's flow layout fails or has flaws and the pairs have fewer. LILA_QR_PAIRS=1 forces it; LILA_QR_NO_PAIRS=1 never. On the transmission 4 of 45 parts take it. QEM triangles instead of isotropic ones (LILA_QR_PAIRS_QEM) pair badly (half single) and lost cube creases.
- The retry picker counted flaws but not missing surface, so an attempt missing a part could win; the pairs count uncovered surface too.
- Patch remesher (src/retopo/PatchRemesh.cpp, LILA_QR_PATCHES=1, off): creases and curves traced in the field from poles and concave crease corners along mesh edges, repaired until every patch is a disc with 2 to 6 corners, edge counts by integer least squares, Takayama patterns per patch. Works on the cube; poles near hole rims give wandering curves and patches with 7 to 11 corners on the drilled box, so it falls back. Left: pole placement clear of creases, candidate selection, layout cleanup, count.
- Left: run time, face count over target (the per-part floor), a cleaner layout than pairs where the flow layout fails, the flange's jagged holes.

# Quad Remesh: hard-surface patch layout as a motorcycle graph (main, 2026-12-17)

Jared: the transmission's disc must keep its flows, loops and edges. The disc is welded and closed with real 90 degree creases on every rim (not a source problem). Reference: QuadWild-BiMDF v0.0.2 (GPL-3, run as a binary only, nothing taken from it) holds 81-94% of the disc's creases at 3-11k faces and 59% of the whole transmission at its smallest count, about 28k. The flow layout held 21-33% of the disc at any count.

## Decisions

- The patch path (LILA_QR_PATCHES, still opt-in) lays its curves as a motorcycle graph: separatrices from every pole and concave crease corner are traced as streamlines on the working triangles split in four (in two on large parts), all advancing together, each stopping where it first touches a crease or a trail already laid (0.12 quad), or runs alongside one closer than 0.3 quad within 30 degrees. Each is laid on the shortest edge path through the triangles it crossed. Patches come out four-sided where the field allows.
- Sizes are scaled to the face count before the layout, so spacing is judged at the quads' real size.
- Crease clean-up first: gaps closed, open runs under 3 quads dropped, runs closer than 0.4 quad to a stronger parallel one dropped (threads, stacked chamfers).
- Repair loop of 20 rounds: curves beside slivers dropped, open ends carried on, rings cut by two geodesic runs, patches still failing after round 10 split by farthest-point regions, slits softened late, loose curve stubs trimmed to their junction every round, more than 6 corners keep the sharpest 6, fewer than 2 get 4.
- Counts: an edge per 36 degrees an arc turns, parity paired across the patch graph, at least 4 edges round a patch; final relax with crease points pinned.
- Assemblies share faces by area plus a strip 4 quads wide along each part's creases (bolts got 41 faces by area and came out as paired quads). This applies to the default path too.
- A part that comes back with no faces (bolts at 25 faces in the flow layout) is asked again with twice the faces, up to three times, then kept as it was.
- Patches are now on for hard-surface parts, compared with the flow layout: patches are kept when they hold more than 5% more of the creases, or more than 1% more with no more flaws and poles; a tie goes to the flow (cube, cylinder). LILA_QR_NO_PATCHES=1 turns them off. Crease poles: a field pole within 1.25 quads of a crease corner sends no curves (the cube came out with 13 poles, now 8). Suites retopo, uv, bake pass; rig fails only on the unrelated piecesModifier/splitPlane classification.

## Measured (patches, countTolerance 0)

- Disc alone at 2500: 3593-3827 faces, 64-72% held (77-79% of 90 degree creases), against 21% for the flow layout.
- Transmission at 28000: 37.6% (50% of 90 degree), against 27% before the budget change and 59% for QuadWild; bolts 3% -> 40%, disc 63%, housing 17% (QuadWild 51%). Run time about 210 s.
- Bug that mattered: the contact cache was per curve instead of per segment, so most contacts were never seen and curves ran past each other.

## Left

- The housing's front flange face and bosses; folds in thin strips along rims; the face count overshoots (6000 asked on the transmission gives about 14600); at 6000 the transmission's parts get too few faces for any layout to hold the disc (QuadWild can't go under about 28k on it); comparing with the flow layout doubles the time per hard-surface part (transmission at 6000 single pass about 185 s).

## Follow-up: hard counts and fills on the surface (2026-12-17)

- Edge counts are solved by solveCounts in PatchRemesh.cpp instead of the homogeneous mixed-integer solver: least squares toward each arc's target with opposite sides of four-sided patches as stiff penalties, arcs under one held at one (active set), rounded a fifth at a time; a four-sided patch whose sides still differ drops to an even total (3-8 of 200 on the disc). Odd totals are paired by walks that cross a four-sided patch only between opposite sides, then between any sides, and may end on an arc of an open border.
- Every patch is filled on its own triangles: laid flat by a Tutte embedding (a rectangle for a four-sided patch with matching sides, a circle otherwise), filled there (a grid, or the pattern fill in the plane) and mapped back. The 3D fill cut across patches bending round rounded edges.
- Disc alone at 2500: flaws 262 -> 46, poles 506 -> 337 (QuadWild 281), 69% of creases held by the C++ measure.
- The patch-or-flow pick also rejects patches that stray from the shape (the farthest source point more than 1.5 times the flow's plus a quarter quad): the cone's tip. The transmission's housing goes to the flow layout on that test (its patches miss part of the lower boss), so the transmission at 28k stays at 38.9%.
- Left: the curve layout is still the greedy motorcycle graph with repairs, not a global selection; the housing's lower boss; run time.

## Follow-up: creases, corners and speed (2026-12-17)

- Parts prepared for patches read creases off unfiltered face normals (`Surface::creaseFilterPasses` 0; 6 elsewhere). The bilateral filter blended normals across 35-40 degree edges until they fell under the 30 degree threshold, so half the soft creases never reached the layout. Housing 57.7% -> 66.6% held.
- Corners are decided per node, not per patch (`jointQuarters`): each patch at a node spans a whole number of quarter turns, rounded from its measured angle and adjusted so the node's quarters add up. Transmission 68.0% -> 71.5% held, turned faces 450 -> 354.
- A patch too small for four corners (a ring of three points) opens one side and joins a neighbour, instead of failing every round and sinking the whole layout.
- Hole rims get an edge per 24 degrees of turn (was 36): holes come out round, not octagonal.
- In an assembly the organic test needs 70% of the surface curved both ways (40% alone): small bolts and domed parts were laid out by flow and held 10-30%.
- Speed: parts are laid out in parallel, the flow layout to compare is laid alongside the patches, faces per patch are listed once, the fine surface is split only until it has about 100k triangles. Transmission at 28k 1030 s -> 106 s. Patch and assembly results skip the finer retries in `cleanest` (they never won and cost two more full runs).
- Crease spacing (`fitCreaseSpacing`) is opt-in (`LILA_QR_CREASE_SPACING`): on a ring with crowded creases the working triangles came out 8x the prediction (1.7M) and the cross field solve crashed in Eigen's AMD ordering. Without it the disc and housing hold as much.
- The count solve bounds three- and five-sided patches so their star pattern fits (every side two or more, every spoke at least one; `starBounds`). Before, most of those fills dropped a corner, which put the pole on a layout node. Transmission irregular vertices 4529 -> 3988, turned faces 354 -> 304, for 7% more faces. `LILA_PATCH_STAR_COUNTS` picks the side counts bounded.
- Tried and dropped: smoothing folds after the fills (more flaws), fixed runs from reflex corners (housing stopped converging), lines end to end not counting as alongside (fewer held), star bounds on two- and six-sided patches (more faces and folds than poles saved).

## Measured (countTolerance 0)

- Transmission at 28000: 36450 faces, 70.9% held (90 degree 77.6%, 30-70 degree 64.6%), 3988 irregular, 304 faces turned against their neighbours, 107 s. Default options (count fitting): 29627 faces, 70.4% held, 273 s (was 984 s). QuadWild: 61% at 35062 faces (2797 irregular, 284 turned), 59% at 27942, 62% at 68942.
- Disc alone at 3100: 3635 faces, 84.5% held, 358 irregular, 17 turned (QuadWild 81% at 3122, 89% at 4193). Housing alone at 8862: 11094 faces, 67.5% held, 1338 irregular, 101 turned (QuadWild 56.7% at 9529, 677 irregular, 68 turned).
- Left: irregular vertices (about 1.4x QuadWild): two- and six-sided patches and four-sided ones with unmatched sides still drop corners; the layout has more small patches than QuadWild's. Folds on parts with slits thinner than a quad (the ring's V-notch). Default options still fit the count by rerunning the whole assembly.

## Follow-up: poles and folds (2026-12-18)

- Small lenses (two corners, under four quads of area, no corner point inside) lose their traced curve early and join a neighbour: a lens fills only round two poles. Larger lenses stay (merging a cone's side cut off its tip).
- Star bounds in the count solve are held at a hundredth of the quads' stiffness: as stiff, they left three times the quads unmatched.
- A crease corner where the crease only bends (an octagonal rim's 135 degree vertices) is judged by its bend like any crease point, so a faceted rim stays one line instead of one-quad arcs. Run time halves on the housing.
- A part whose patches fold (flaws over 2% of faces) is laid again with creases thinned at 0.3 quad and keeps that when flaws halve and held drops under 0.2: the ring with a scalloped wall and a V-slit, 416 -> 48 turned faces.
- Patches that stray from the shape lose to the flow layout only when the flow is about as clean (flaws at most twice and ten more).
- Tried and dropped: wider pole cancellation, curvature weight 0 or 0.3, corner cap 5, two- and six-sided star bounds, merging a triangle and a pentagon across a curve, dropping only the unequal side pair of a quad, finer rounding, keeping near-whole angles out of the joint corner adjustment (neutral averaged over 24k, 28k, 32k: single runs vary by +-10% on poles and turned faces).

## Measured (countTolerance 0)

- Transmission at 24k / 28k / 32k asked: 33.2k / 35.9k / 38.2k faces, 66.3 / 69.3 / 69.6% held, 3846 / 3475 / 3460 irregular, 234 / 283 / 279 turned. QuadWild: 59% at 27.9k (2784 irregular, 349 turned), 61% at 35.1k (2797, 284).
- Default options at 28k: 30.4k faces, 67.9% held, 3831 irregular, 275 turned.
- Left: irregular vertices 1.25x QuadWild at 36k, 1.4x at 30k. Almost all of the gap is the housing (1183 against 539): QuadWild's poles sit on the crease lines, ours are spread over the flange faces, from field singularities (about 290, as many as QuadWild's whole interior count) and from 2-, 5- and 6-sided fills (QuadWild has no 2-sided and one 6-sided patch). Closing it needs QuadWild-style global selection of the curves, not more local repairs.

## Follow-up: sizes, small parts and flat faces (2026-12-19)

- Patch sizes are held within 1.5x of their median (`LILA_PATCH_SIZE_SPREAD`): with Hard Surface's adaptivity a flat face came out three times coarser than the rest and filled with skewed quads round a few poles.
- A patch that won't settle is cut across along the field (from its deepest point, the shorter field-aligned run to its border both ways) before falling back to the Voronoi split. Once the layout is valid, patches over 64 quads (not holding an apex) get the same cut, up to three rounds: large patches otherwise fill with rows bent to their corners. The housing's flange face now lays a regular grid.
- A layout within five patches of usable at its last round gets up to ten more rounds; a stubborn patch under eight triangles opens its curve borders (and late on its crease borders) to join a neighbour.
- Parts of an assembly never take the stock (smooth shape) path, and count as organic only past 70% curved both ways: a washer's rims 0.09 apart read as noise at its quad size and it came out at 1% held; now 92%.
- The patch-or-flow pick: on a near tie in creases (within 2%), the one with fewer flaws or poles; and patches also win by more than 0.05 on creases held less five times the flawed share (a paired-quad layout holding every crease with 25x the flaws lost to it before).
- Folding patch layouts (flaws over 2% of faces) are retried side by side with creases thinned at 0.3 and 0.6 quad and with corrugation flattened (`flattenCorrugation`: a crease with opposite-bending parallel creases within half a quad on both sides), and the best by that score is kept.
- Hole rims: an arc's fewest edges from its turning (one per 24 degrees) is a hard bound in the count solve, not only a target: rims no longer come out notched. Thin strips (a pair of sides a quad or less) hold their equal sides 100x harder.
- A part of an assembly whose patches fold over 2% of their faces is laid again with the density doubled within two quads of the folds, kept on the fold-weighted score: the ring's folds no longer swing run to run.
- Slivers are patches under half a quad wide (was 0.3): the strips between 0.3 and 0.5 filled with stretched quads. Disc at 2443: held 77.8% -> 84.2%, turned 12 -> 1, faces 3932 -> 3387; housing turned 198 -> 79, twice as fast.
- The denser relay of a folding part lays patches only (no flow comparison, no fold retries): the ring took 236 s of a 267 s run.
- The count fitting judges a retry's flaws by their share of its faces: a smaller count was rejected for a few more flaws in absolute terms and the result stayed a third over the target.
- Thread-local flags (in part, flow only, denser pass) are saved and restored by every task that sets them: a TBB task can run on the waiting thread, and a leaked flag laid the count retry's whole assembly as one part, so the default run changed from run to run. Runs are now byte-identical.
- The count retry is kept unless its flawed share more than doubles (or rises a point): fewer faces fold a little more, and the count asked for matters more.
- A patch layout that no early repair can mend jumps to the late rounds' fallbacks instead of failing (a nut's two reflex corners sent it to paired quads).
- The post-layout cuts across only take broad patches (width over three quads): cutting a long strip left skinny stretched bands on the disc.
- Tried and dropped: splitting six-sided patches corner to corner (faces +40%, more folds), support loops laid a quad out round small rims (helped where they fit, skewed strips elsewhere), cutting only four-sided patches, projecting fills onto the working triangles, curvature weight 0, no crease-junction field constraints (layouts failed), batch removal of curves by predicted poles.

## Measured

- Transmission, default options at 28k: 29510 faces, 67.7% held (QuadWild 59.1% at 27942), 2979 irregular (2784), 338 turned (349), no part on paired quads, 352 s, deterministic. countTolerance 0: 37149 faces, 66.9% held, 2851 irregular (QuadWild 2797 at 35062), 217 turned (284).
- countTolerance 0 at 28k: 37947 faces, 66.6% held, 3110 irregular (QuadWild 2797 at 35062), 311 turned (284), 142 s.
- Left: at the default count the disc still has stretched strips and fans between its holes where QuadWild lays clean rows; flat faces come out coarser than QuadWild's even grid (sizes spread 1.5x); run time about 6 minutes for the transmission. The disc needs QuadWild-style global selection of the layout curves.

# Quad Remesh: hard-surface patches by global selection (main, 2026-12-22)

The greedy motorcycle layout and its repair rounds are gone. The disc's stretched strips and fans came from curves stopping at the first line they met, and from edge counts forced through the bad patches that left.

## How it works now

- `PatchLayout.cpp`. Every working point has slots, one per quarter turn (`Slots`). A curve takes the slots it enters and leaves by, so curves cross squarely or end on each other and never run into one another, and a patch's corners are counted instead of measured off zigzag angles. Curves run full length from every pole and concave crease corner, bent up to 20 degrees to end on a pole or corner they would pass within 0.7 quads.
- Cells that aren't discs are cut along the field, and the cut carries on across each crease it reaches: without that, rows either side of a rim miss each other and rings spiral. Cells that are large or would stretch get extra lines, so there is something to choose from where the field has few poles (a cone).
- `CellJoiner` chooses which cells to join. One cost per patch: poles for its corner count, stretch for unequal sides, 6 for a corner turning inwards. Greedy first, then the costly patches are taken apart with their neighbours and joined again in shuffled orders.
- `PatchCounts.cpp` solves the edge counts by walks that change each line they cross by one. Within 5% of the exact integer optimum on the disc (checked with an MILP outside Lila). A line may shrink to a point, which snaps two T-ends either side of a crease into one crossing.
- `PatchSmooth.cpp` evens the quads out: a corner cost that keeps rising through zero opens folds, points stay on their own piece of surface between creases, and crease points slide along their crease at a cost for cutting across its curve. Whole rims turn together, which straightens rows across a ring.
- Eight layouts per part with different weighings are laid side by side and the best kept by measured quads (`PatchMesher::cost`). Which one wins can't be told beforehand.
- Quads are all one size (was within 1.5x of the median), unless density was painted.
- In an assembly each creased part gets at least enough faces for five quads across its diagonal, and the large parts give up the difference. At 6000 on the transmission every bolt got 25 faces and came out as a six-face box.

## Dropped

- The retries with creases thinned harder or corrugation flattened, and the denser relay round folds. They stopped winning.
- Poles in strips narrower than 0.9 quads: noise that twisted an O-ring's rows.
- A price above 3 for sides a quad apart: fewer poles, more stretch and folds.

## Measured (Hard Surface, symmetry off)

- Transmission at 28000: 27930 faces, 72.7% of creases held (QuadWild 59.1% at 27942), 1663 irregular (2784), 36 faces turned (349), 199 quads with a corner past flat (1397), 113 s (was 352). Byte-identical on a second run. From Rob's scene file itself: 29488 faces, 2164 irregular, 33 turned.
- At 60000: 61770 faces, 2833 irregular, 202 s. At 6000: 8157 faces, 55% held (18.7% before). It goes over and says so: the small parts need that many.
- Drilled plate with three holes: 32 irregular, the fewest it can have (8 box corners, 4 poles at each rim). O-ring thinner than a quad: none.
- Suite retopo passes, with new tests for the plate, the O-ring and repeat runs.

## Left

- The scalloped ring holds 87 of the bad quads: its grooves fade out in the source and one gap is a tenth of a quad wide.
- Two-cornered patches with sides under two quads still fill round a tight pair of poles. Making grids of them (0.5 instead of 2) was no better overall.
- Mirrored results still follow the flow; patches can't mirror.

# Quad Remesh: mirrored patches and two-cornered patches (main, 2026-12-23)

## Mirrored hard surface

- The positive half is laid out with the symmetry plane as a border, then mirrored and welded. The cut is closed with covers (a cone per border loop) so the rest of the layout still works on a closed surface. Curves meet the cut at right angles because its points count as straight for the surface side. Covers get no quads.
- Lines that lie on the cut belong to one patch only, so the edge counts let a walk leave the surface there and come back (`outside()` in `PatchCounts.cpp`). A line from cut to cut gets at least two edges, because one edge would lie on its own mirror image.
- Points on the cut are pinned to the plane, so the middle is one straight loop and the result is exactly symmetric.
- In an assembly, parts clear of the plane are laid out once and mirrored. Parts that cross it are mirrored themselves.
- Method Patches with Symmetry Auto mirrors a symmetric mesh. It used to turn symmetry off.

## Tight pairs of poles

- Each of the eight layouts with two corners on at least one patch in 40 is laid again with those patches as grids (`LayoutChoice::gridLenses`, `cornersOnLens`). The grid is taken only when it costs 15% less than the best plain layout and has no more poles.
- Corners are placed half way along each side, or both on the longer side when it is much the longer. Lowering the length limit alone changed nothing on the bolts, because no node lies near the middle of such short sides.
- At a 10% margin one bolt of the transmission switched and added poles overall. At 15% the transmission is unchanged.

## Small parts (2026-12-24)

- Parts under 1000 faces with a light surface (under 12000 working triangles) try 24 more layouts when none of the first eight is good (cost under 0.3).
- On those parts the layout's cost also counts how far quads lie off the surface and how uneven their sizes are. Without the first, the cheapest layout of a 110-face bolt cut straight across its flange. Both made the disc and the housing worse (213 to 253 and 521 to 681 poles), so larger parts don't use them.
- Quads whose poles cancel when two opposite corners join are collapsed (`joinPoles`). Bolt at 110 faces: 30 to 16 irregular points, no pole pair closer than half a quad. At 220: 27 to 16, but 178 faces.
- Bolts at 300 and 440 faces still get squeezed rows round the socket. All the layouts tried there are poor, so it is the layout or the counts, not the choice.
- Judge big quads with a depth-buffered render. Sorting whole quads by depth draws them wrong.

## The scalloped ring (2026-12-24)

- Its folds come from strips 0.15 to 0.25 of a quad wide between creases. Smoothing alone never cleared them: ten times the rounds, a softer edge per quad, slides limited along the crease and wide searches all left 80 to 110.
- Parts where over 1% of quads fold are laid again with creases let go within 0.25 quads instead of 0.15. 0.35 and 0.5 lost more creases for few fewer folds.
- Where a groove fades out, both sides of its crease are one sheet, and points slipped round its end. Points and quads there now use only their own patches' surface (`CreasedSheets::part`).
- Quads still folded are relaid one at a time by a collapse or a turned edge, with the points three rings round evened (`openFolds`).
- Ring at 4400 faces: 87 to 25 folded, 5 of them by more than 3 degrees. The rest are corners lying flat along a crease.
