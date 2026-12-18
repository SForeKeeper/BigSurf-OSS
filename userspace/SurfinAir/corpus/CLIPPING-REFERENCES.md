# Clipping references and limits

Research checkpoint, 2026-11-10, for #105. These sources provide algorithmic
context; none establishes the measured Apple G13 diagonal-selection rule.

| Primary source | Relevant content | Limit for this investigation |
|---|---|---|
| [Olano and Greer, Triangle Scan Conversion using 2D Homogeneous Coordinates](https://userpages.cs.umbc.edu/olano/papers/2dh-tri/) | Computes coverage and interpolation in homogeneous coordinates; introduces clip edges without splitting the triangle or generating clipped attributes. | A single unsplit interpolation plane does not explain our measured piecewise native field. This is an inference from our captures, not a claim by the paper. |
| [US6577305B1, Apple/Raycer setup with unified primitive descriptors](https://patents.google.com/patent/US6577305B1/en) | Describes tile-relative setup, vertex sorting and screen-tile clipping. | Historical design. No established mapping to G13 or to its near/far clipped quadrilateral diagonal. Its tile clipping must not be confused with the homogeneous depth clipping under investigation. |
| [US7616218B1, clipping graphics primitives](https://patents.google.com/patent/US7616218B1/en) | Describes clipping edge pairs against planes using a clipping unit and stored vertices. | Does not establish the observed diagonal choice or G13 behavior. |
| [US8243070B1, triangulation for accelerated polygon rendering](https://patents.google.com/patent/US8243070B1/en) | Adobe polygon tessellation design. | Not evidence for Apple's fixed-function clipper; exclude it from hardware-rule inference. |

The local measurements constrain a future model:

- Native diagonal preferences survive cyclic input rotation and the tested
  reflections/depth swap. Uniform homogeneous scaling also preserves bytes.
- Per-vertex W normalization changes two preferences; constant W=½, 1 and 2
  produce the same outputs. A literal W=1 special case is insufficient.
- Shortest/longest diagonal rules in projected or homogeneous coordinates have
  counterexamples. Active-plane distances of the surviving original vertices
  tie in the nineteen saved quadrilaterals.
- Fitting interpolation numerators independently confirms the same preference
  in fifteen identifiable polygons, including the important counterexamples.
  Four thin polygons are rank deficient in that analysis.

Evidence and exact denominators are in [COVERAGE.md](COVERAGE.md), particularly
`quad-homogeneous-diagonal-stage.json`, `quad-native-plane-fit-stage.json`, and
`quad-clipped-w-scale-stage.json` in the recorded evaluation artifacts. The next
useful discriminator is relative W variation with fixed projected geometry;
neither these references nor the current controls justify a compiler rule or a
change to numerical acceptance.
