# OSGB Geographic Local Coordinates Design

## Problem

`TAOYUAN-V2.1` declares `EPSG:4326` and a geographic `SRSOrigin`, but its OSGB
vertices are local metre values. The same source tile contains positions near
`(84.8, 23.3, 108.8)`. Treating those values as absolute longitude, latitude
and height produces multi-million-metre B3DM positions and bounding volumes.

Within this project, the observed source vertex must remain near
`(84.8, 23.3, 108.8)`, while the root transform translation must remain at
Earth-centred magnitude. These numeric invariants detect both double placement
and accidental loss of global placement without any external project dependency.

## Design

Add `CoordinateStorage::LocalENU` as a third storage semantic:

- `Absolute`: complete coordinates in the declared CRS.
- `RelativeToOrigin`: offsets in the declared projected CRS units.
- `LocalENU`: `SRSOrigin` is the geographic anchor, while vertices are already
  local east/north/up metre values.

At the OSGB metadata boundary, geographic EPSG/WKT selects `LocalENU`;
projected EPSG/WKT retains `RelativeToOrigin`. Generic EPSG/WKT factories remain
`Absolute` by default.

For geographic OSGB, B3DM positions and bounding volumes stay local and the
ENU-to-ECEF root transform applies global placement exactly once.

## Verification

- Test the observed Taoyuan vertex and require it to remain local.
- Keep existing absolute and projected-relative tests green.
- Build the C++ library and coordinate regression target.
- Convert to a fresh directory and assert B3DM positions remain below one
  kilometre for the observed tile.
- Assert the root transform translation magnitude exceeds six million metres,
  so global ECEF placement occurs exactly once.

## Constraints

- Preserve existing uncommitted changes.
- Add detailed comments at storage selection and conversion.
- Do not create a Git commit.
