// The batch buildings' plots on the GPU (CityEditGpu C1, scheme one; the user's rulings of 2026-11-18 and 11-19, CityEditGpu_Plan.md 6.1).
//
// The base (the user's 底稿)
//  - Laid out on the GPU (CityEditGpu wave 8 L8: CSCityLotsLayoutGpu.h, CSCity::LayoutLots' rule there), the whole network, from what the
//    network has then: its roads, anchors, streets' reserved plots and lot settings. At the first build, when the batch buildings come back
//    on, when the content goes (ACSRoadNetworkActor::DestroyContent), when what the plots are made from changes (the lot settings, Lots' Seed
//    and Vacancy too, the building tile size, the network's transform, the snapshot's terrain, the prefab data, whether the kit has a plinth),
//    and with the details panel's Rebuild button (ACSRoadNetworkActor::RebuildAndRelayout; the user's choice of 2026-11-23): the roads there
//    then are the base's from then on. A build (Rebuild() in C++ and Python, every edit) leaves it as it is: a road drawn since has no plots of
//    its own until the street layer is laid out again (below) or the button lays the base out again; one of the base's taken away or moved
//    off, its plots stay where they are until then (Projection, below).
//  - Its rows are the layout's candidate addresses (an anchor side's slot each, NumRows of them: room for the slots the building maps' sizes
//    can make, and for anchors to come), each its plot's or none, fixed for this FLotsGpu (BaseSerial, unique to it): nothing grows while
//    roads are dragged or maps painted. Vacant plots are none.
//  - CityEditGpu wave 9 L8, the street layer laid out again in part (Reslot; the user's ruling of 2026-11-25: the roads that changed, both
//    sides): once a road edit settles, the street layer is packed afresh from the roads as they are now. The anchors that came (a road drawn,
//    moved or reshaped) are given rows and addresses of their own (free ones, else room left past those laid out) and slots, those that went
//    have their rows emptied (free from the reslot after). Every other side within reach of what changed since the street layer was last
//    packed (a road or a street's reserved plot that came or went, an anchor that came or went) keeps its rows and slots and has its
//    candidates laid out again among the roads as they are now: only its plots near the change take other shapes, and every row that can
//    change is then laid out among the roads its columns are kept among (R0, below; a candidate laid out among roads that changed since would
//    keep its columns among the new ones and stand over them uncut). Every candidate gives way again and only the rows that come out
//    otherwise are written. Farther anchors keep their candidates as they were. A plot's id is its slot's middle's (CityEditGpu wave 11 L,
//    the user's ruling of 2026-12-07; CSCityLotsLayoutGpu.h's bCentreIds, which a reslot keeps): an anchor moved has new ids, and looks, for
//    its plots, and has the old ones back once it is moved back. With no room left, the network lays the base out afresh.
//  - CityEditGpu wave 9 L8 (CSCityLotsInterior.h): with the interior layer, its rows come first, laid out on their own along a direction field
//    over the region round the roads (no road is in it); the derive only cuts its plots (FLotsGpuSettings' Interior*), never projects them.
//    The street layer's pieces cut them too, a Gap round each, as they stand once the same derive has done its street rows (those go first;
//    their pieces binned in a grid of their own between the two). A build derives again the interior rows round the street rows it derives
//    (ACSRoadNetworkActor's interior ring), so that every interior plot is cut by the street plots as they now stand.
//  - Where the building maps change (the field's boxes), it is laid out there again on the GPU (Reslot too; CityEditGpu wave 8 L8): from the
//    inputs it was laid out from last (the last reslot's packing, else the base's) and the maps as they are now, the anchor sides within reach
//    of the boxes, every candidate giving way again; the rows that come out otherwise are written in place, their columns kept again among the
//    roads and the streets' reserved plots as they were when the street layer was packed (R0: their copy), and listed back (LandLayout moves
//    them between base tiles). The rows, BaseSerial and the current set's room stay as they are; the rows changed are derived again after it.
//  - Its Place is the terrain's only (the snapshot's ground, the plinth's seat). Paths and terraces are not in it: the GPU sites every plot
//    against them as they are now (below), so a path or terrace taken away gives the plots back.
//  - It stays on the GPU as it is, with, for each plot, what its columns met in the base (lo0, hi0) and a fingerprint of the obstacles round
//    it (the base pass, right after the layout, which reads back each row's base tile: BaseLotsIn, BaseTiles); edits never change it
//    (BaseForTest reads it back). Its plots' pieces come with the derive of every one of them after that.
//  - Decoupled (CityEditGpu wave 12 D2, the user's rulings of 2026-12-08: the base has nothing to do with the roads, only with the building
//    maps; CSCity.LotsBaseDecoupled, LotsBaseDecoupled). 0: all as the rest of this file has it, bit for bit (the derive's LOTS_DECOUPLED 0
//    permutation is the code it was). 1, the default since the user's ruling of 2026-12-11 (as are Facing, Seat and Projected):
//     - The base proper is the interior layer (whatever Lots.bInterior says; the wave field for now; its backs never slanted) over
//       Lots.BaseArea (a box in the network's own x and y, m, through its transform; of no area, none). Not set, the level's first network
//       (the first in actor order, as ACSCityLotEditActor::Active takes the first manager) is given its default box and keeps it (2026-12-11:
//       round its roads, within the snapshot's playable area; ACSRoadNetworkActor's CSRoadNetworkActor_DefaultBaseArea): none for another
//       network (warned when its base is laid out), none for the first with neither a road nor a snapshot. A street layer alone then: as ever,
//       but for what follows. It is laid out on the network's plane (no terrain, no plinth), its signature without the terrain
//       and the plinth (with the area, the field and InteriorDepth; the road assets stay in it, the street layer being laid out with them),
//       and it is laid out with no road too: the interior rows laid out with roads are those laid out without, bit for bit.
//     - The street layer is laid out along the roads at load and again once each road edit settles (Reslot, whatever Lots.bReslot says),
//       without the terrain (no plot left out by the layout's own 3 m rule: the seat decides) and without the streets' reserved plots: the
//       derive takes those as buildings placed by hand (in no base and no fingerprint; one over a column's front closes it, one behind cuts it).
//     - Every road has street plots along it whatever its prefab zones (CityEditGpu wave 12 D2b, the user's ruling of 2026-12-08: the plots
//       near a road all attach to it, their height checked): highways, bridges and public transport lanes too (CS2's prefabs without zone
//       blocks), and it claims its side as a zoned road does. Not a garage's driveway (CSCityGarage: one building's way in, derived from it,
//       not a road drawn), which still has none. An unzoned road's anchors carry no air blocks (those hang along the zoned roads alone).
//     - A street piece is attached to the road its front faces only where that road's surface at each end of its front (its centre curve's
//       z at the end's foot, a bridge's or a tunnel's too) is within 3 m of the ground the piece stands on there (D2b): wholly on a terrace,
//       its top; else the seat's ground, the snapshot's terrain or else the network's plane (a plinth is how a building stands on the
//       ground, none of it). Otherwise it is not written: the base shows there, cut by that road as by any (bridges and tunnels still block
//       plots), the interior ring deriving it again. A plot kept for too many obstacles to tell is not held to it.
//     - Every derive seats its pieces (Seat, below, whatever CSCity.LotsSeatInDerive says) on the ground as it is now (SetDecoupled: the
//       snapshot's terrain, the kit's plinth); when that changes, every base plot is derived again at the next build, nothing laid out. No
//       piece is narrower or shallower than the least plot a size paints (three of the widest bay, MinWidth, 4 m; the user's answer 8).
//     - A street piece over an interior row's column's front (grown by a Gap) pushes that front back to where the pieces over it end, as a
//       road would; the rest stands if it is deep enough (the user's answer 13). A reserved plot over it closes it, as ever.
//     - While a road is dragged (its anchors gone since the last reslot: SetHidden), a street row of theirs whose road has left its front (no
//       column has a road in front within a Gap of where its base front faced one; or none is in front) stands no more: the base under it
//       shows, the interior ring deriving it again (the user's answer 6), until the reslot lays the street out along the road where it is.
//     - The Rebuild button lays both layers out again, as ever; so does a prefab's clearance or the road assets changed (the interior layer
//       comes out the same).
//  - Facing (CityEditGpu wave 12 D3, the user's answers of 2026-12-08: one side a line, the plots facing the way painted, Lots.FieldAngle
//    where nothing is, no-build a density of its own; CSCity.LotsFacingField, LotsFacingField). 0: all as the rest of this file has it, bit
//    for bit (the layout's LAYOUT_FACING 0 permutations are the code they were). 1, the default since 2026-12-11: wherever the
//    network has an interior layer (decoupled, the base proper; else with Lots.bInterior), it is the facing layer (CSCityLotsInterior.h has
//    its rules; PackFacingInteriorLayout): lines traced on the GPU along the facing map in the world's 256 m tiles, each line's plots on its
//    one side facing the way painted, none over the density map's no-build. With neither, nothing changes. It is signed (a network lays its
//    base out afresh at its next build after the switch flips). Where the maps change, it is laid out again a tile at a time (Reslot): the
//    tiles whose lines or slots read what changed traced again (a serial of their own, InteriorReslotSerial), the tiles round them whose plots
//    can give way to theirs giving way again (FacingRelayoutTiles), every other row as it was; the rows that come out otherwise are written,
//    as ever. A layout whose maps are those of a layout laid out afresh comes out the same, bit for bit.
//  - PaintedOnly (CityEditGpu_Plan.md item 17, the user's ruling of 2026-12-14: where the base lies is painted, the box only bounds it from
//    outside; CSCity.LotsBasePaintedOnly, LotsBasePaintedOnly). 0: all as the rest of this file has it. 1, the default, with Decoupled and
//    Facing over a base area (the network's decision, signed: a network lays its base out afresh at its next build after the switch flips):
//    a building cell with nothing painted on any of the four maps (CSCityFieldBuildingMaps.h; a level with no maps has none painted) is
//    no-build to the base. A facing slot with any such cell over its band is unused, as over the density map's no-build (CSCityLotsLayout.usf's
//    LayoutUseSlot), and a projected push sweeps over none (CSCityLots.usf's LotsQuadNotBuilt; SetDecoupled). The density map's no-build stays
//    what it was, painted not to be built (the way to take the base off painted cells). The street layer, the coupled base and the interior
//    layer's waves are not touched: a network with no base area keeps its street layer, painted or not.
//
// Edits: only the plots near what changed are derived again, from the base against the obstacles as they are now (LotsDeriveCS, a thread
// group a plot), and stay on the GPU as the current set:
//  - Obstacles: the roads, from the network's road map (CityEditGpu P8, the user's rulings of 2026-12-03; CSRoadMapGpu.h; SetRoadSource,
//    FLotsRoadSource): every valid record, bridges and tunnels too (they still block plots), its centre curve (curve 0) as the map's chords
//    (the ground's and the terraces' chords, within 2 cm of the curve), each chord a box as far round it (across it and past its ends) as its
//    prefab's default half width and half its setback (the table by the map's prefab ids; a prefab the road assets do not know is no
//    obstacle, one past the table makes the plot too many to tell). A road the map does not hold (no composition) is none. A record is
//    looked for in the map's grid (32 m cells, 512 x 512 buckets) round the plot's strip grown by as far as a chord's box can reach past its
//    record's box (half as much again as the widest reach, and 8 cm), once (in the first cell its box shares with that). The base pass,
//    every derive and R0 (the map's records copied when the street layer is packed, with the grid the map had then) read the map alike, so
//    that a plot whose roads did not change is the base's exactly. NoteRoad keeps each road's box by its input key (what changed round it,
//    for the next reslot); the air blocks read the map too (CityEditGpu P8 step 3, CSCityAirLotsGpu.h). A prefab's entry of the table that
//    changed lays the base out afresh. Then every reserved plot grown by half a Gap (more than eight corners: its smallest box), of its kind
//    (ELotsReserved).
//    Paths are not obstacles: they only site plots.
//  - Reserved plots only cut (CityEditGpu wave 8 L8; the user's ruling of 2026-11-20 for buildings placed by hand): no plot's front faces one.
//    The projection below (the chain over a column's front, the first obstacle in front, the next one behind and what is behind a cut) is of
//    the roads alone; then a reserved plot over a column's front (as the piece now stands) closes the column, and one behind it cuts it there,
//    with nothing behind it (what lies past it faces no road). A street's reserved plots are in the base (it is laid out round them) and in the
//    base's fingerprint; a building's placed by hand are in neither: the base never changes with them, a plot they stand over is never the base's
//    as it is, and taking one away gives the base back. Within half a centimetre of a piece's front or back or of a column's sides a reserved
//    plot does not count (the base's plots end half a Gap from a street's, which the rows are grown by, or as much as a quarter of a centimetre
//    nearer: CSCityLotsLayout.usf's LAYOUT_RESERVED_SLACK).
//  - Affected: a plot whose obstacles over its strip (across it, from the deepest a plot can be and a setback in front of it to its back, in
//    its own frame) sum to the base's fingerprint is the base plot exactly. Otherwise its 16 columns (strips across it, s across the plot, t
//    back from its base front):
//    per column the first obstacle the column's ray meets in front (lo: where it ends; or, the front itself covered, where the chain of
//    obstacles over it ends) and the next one behind (hi).
//  - Projection: the front follows the obstacle in front back: per column lo - lo0 (none in front in the base: lo plus half that road's
//    setback, so that the front keeps the whole setback from its kerb). The front stays straight: the most of its columns' (no column nearer
//    its road than in the base); a column with nothing in front within reach does not count (a road gone: the base's front). It never comes
//    forward of its base front (CityEditGpu wave 11 L, the user's ruling of 2026-12-07): a road moved off or taken away leaves the plot where
//    it is, and the land it leaves takes no street plot until the edit settles and the street layer is laid out again along the roads as they
//    are then (Reslot). The interior layer's plots come back there at once only where that road alone cut them: the plots left standing still
//    close the rows under them until the Reslot takes them away. Only the first obstacle a column's ray meets counts, so a plot never reaches
//    past a road and the two sides of a road each keep to their own kerb.
//  - Cutting: where a road now comes nearer behind the front than in the base (hi < hi0) the plot is cut there; a column with no room
//    left (a road along it) is closed. The open columns in runs; a run is a plot: its front the most of its columns', its back the line
//    under every column's limit and the base's back with the most area at one of LayoutLots' 13 slants (-1.5 to 1.5, the same small
//    penalty for a slant): a rectangle or a trapezoid cut at the back (the shape fix), trimmed a column at a time while it is too small.
//    At most two from the front (the larger keeps the base plot's id, two at least a Gap apart) and one from behind the obstacle that cut
//    it (its front at that road's kerb and setback, facing it as the plot did). Narrower or shallower than the least size: left out.
//  - Unchanged in effect (front shift 0, nothing cut or closed): the base plot exactly, bit for bit. So a road taken away gives the base back.
//  - Site (the rule every building on the ground keeps, CSCitySiteGpu.h; on the GPU, every plot written): a path within LotPathClearance of the
//    Width by Depth rectangle, or a terrace's side through it, leaves it out; wholly on one terrace, it stands on its top (with a plinth seated
//    level on it).
//  - Storeys (CityEditGpu wave 8 L8; the field's building maps, CSCityFieldBuildingMaps.h): every piece written, the base's as it is too, takes
//    its height from the storeys painted under it: of the 4 m cells whose middles lie in its Width by Depth rectangle, the count painted most
//    often (the smaller of two as often; the user's choice of 2026-11-23; CSCityLotsStoreys.ush's LotsPieceStoreys, which the city streets'
//    scan shares, CSCityStreetLotsGpu.h), times the kit's storey (LotsStoreyHeight; a style kit of another storey rounds it to its own); none
//    painted there: the height drawn for it. Only the height changes, so only the plot lane of the tiles
//    under a stroke changes and they are written again, their plots where they were (nothing else is laid out). A storey of another size
//    derives every base plot again.
//  - Seat (CityEditGpu wave 12 D1, the user's rulings of 2026-12-08; CSCity.LotsSeatInDerive, LotsSeatInDerive). 0: every piece keeps the
//    heights its base plot was laid out with, bit for bit as before (the derive's LOTS_SEAT 0 permutation is the code it was). 1, the
//    default since 2026-12-11: every piece written on the ground (sited 1; not a plot kept for too many obstacles) is seated where
//    it now stands, its height kept; the layout still works its heights out (and keeps its own 3 m rule), and the derive does not use them.
//    It faces a road where both ends of its front do: the road its end columns' fronts face (the first in front, or the chain's last over
//    the front; behind a cut, the road that cut it), else the nearest column's in from that end; a bridge or a tunnel is none (a piece
//    facing one stands on the ground). Its front's heights (FHS, FHE): facing a road, the road's centre curve's z at the foot of each end
//    (on ROADMAP_MAX_STEPS equal chords, within the map's own); else the ground's there: the street layer's Place, the snapshot's terrain
//    as the layout reads it, else the network's plane. On the terrain, a piece facing a road whose height midway along its front is more
//    than 3 m above the ground under its highest corner or more than 3 m below that under its lowest, or one facing none whose corners'
//    ground spans more than 3 m (the user's ruling: a slope), is not built. With a plinth: its base at the higher of its front's heights,
//    its drops to the ground under its rectangle's corners (the terrain; else facing a road its front's heights between its ends; else the
//    plane); without one: half a metre into the ground under its lowest corner (facing a road with no terrain: the road's height midway
//    along its front), no drop. Seated, a plot kept as its base had it is derived with its columns too (the roads its front faces), and the
//    plots round where the road map changed since the last derive started are derived again with every derive (ChangesSince's boxes
//    within as far as a change bears on plots, the interior rows round them too: a junction's surface reshaped with no road's key
//    changed); every plot where the map cannot say (a whole build's Replace). Flipping it derives every base plot again at the next build.
//  - Projected (CityEditGpu wave 12 D6a, the user's answers of 2026-12-09: the plots near a road are cut or pushed to its setback line, the
//    rest stand as the base has them; CSCity.LotsProjectToRoads, LotsProjectToRoads). 0: all as the rest of this file has it, bit for bit
//    (the derive's and the grid passes' LOTS_PROJECT 0 permutations are the code they were). 1, the default since 2026-12-11, with
//    Decoupled and a base over an area (Lots.BaseArea, the level's first network's default box if not set; with none there is no base to
//    project and the street layer stays, as Decoupled alone has it, so that no network is left without plots; the network's decision,
//    SetDecoupled), the derive's LOTS_PROJECT 1 permutation:
//     - The street layer has no pieces: a street row derived writes none (ACSRoadNetworkActor lays none of it out: CityEditGpu wave 12 D6a-3).
//     - A road's obstacle reaches out to its setback line (half its setback past its reach), so that a column's front at a road stands on that
//       line; every plot with anything over its frame grown by ProjectReach and a Gap is worked out again (its obstacles reach further than
//       its fingerprint), one with nothing there (no road, reserved plot or building placed by hand) or too many obstacles to tell stays as
//       the base has it, its corners too (2026-12-11: the columns had squared a turned plot's off). An interior
//       row's columns pick its pieces as ever; then each piece's edges move, its front and back first, then its sides, each corner along the
//       line of the edge next to it (the sides of a row's pieces stay parallel). Stage 1: an edge a road reaches into the base plot over is
//       cut back to that road's setback line, never out of the base plot's rectangle (a corner whose ray meets no road to that rectangle's
//       side); how far both corners of an edge can go on to a setback line within ProjectReach (onto a ground road with plots along it, within
//       3 m of the ground, the user's ruling of 2026-12-08) is its push. What a cut or a push sweeps keeps out of every road's clearance and
//       off the reserved plots, the buildings placed by hand and the paths, a Gap from the row's other pieces, on the piece's terrace. Stage 2
//       takes each push whole or not at all, where it keeps a Gap from every neighbour's stage 1 shape and from each push another may take (a
//       front or back push heeds the others' fronts and backs, a side push all four); a side's only where the front and the back went as
//       stage 1 had them. So no two pieces come within a Gap of each other.
//     - The shape left (convex, its corners 45 to 135 degrees) is built as the rectangle inscribed in it on the base plot's axes (no slanted
//       wall: the user's answer 3), at least MinWidth by MinDepth. It faces the first of its edges on a street's setback line (front, back,
//       then the sides: a side's swaps width and depth; none, or too narrow so: the base front, the user's answer 2), seated on that edge's
//       roads at its corners (Seat), its room two half setbacks of them. Else it falls back: unpushed (level 1), cut at its front and back
//       alone (2), not cut (3: the columns' piece), none. Its corners are the shape's; its middle, front and size the rectangle's.
//     - Two stages, so that a piece comes out the same whichever order the GPU runs the plots in and whichever were derived before (only the
//       base and the obstacles as they are now): stage 1 over the rows asked for and the interior rows of the base tiles ProjectRing round
//       theirs (records alone: each piece's stage 1 shape and pushes, what its neighbours' stage 2 reads), the records binned (the street
//       layer's grid passes, LOTS_PROJECT 1), stage 2 over the rows asked for. The caller derives again every row whose stage 2 reads a
//       record that may have changed (ACSRoadNetworkActor's ring round a change: ProjectRing too).
//     - Its flags (FLotPiece) say what was done; CSCity.LotsReport counts them.
//  - Tile: the building tile its middle is in, worked out on the GPU from the network's frame (FLotsTileFrame: squares of the world,
//    BuildingTileCm wide).
//  - Its pieces go into the current set (LotPieces a base plot) and, for the CPU, into a compact list of the plots asked for, read back
//    with the city's GPU writes (CSCityGpuWrite.h): nothing waits.
//
// Which building tiles to write (G3's table, CSCityGpuDirty.h; LotsTilePrintCS): a tile's two lanes are the pieces whose tile it is (all
// they hold) with the air blocks whose middle is in it (AddLotsAirPasses), and the field's facade cells (overhang, corner, building style)
// round each piece's and block's box, a cell more; each with the writes' seed (the kit and style kits, the meshes, their yaw, the air
// blocks' settings). The candidates are the tiles within LotsRadius of the base tiles
// derived again (a piece lands at most that far from its base plot's tile). Only terraces, paths, roads and settings move plots (the A3
// rule): a style, overhang or gap stroke derives the plots there again and they come out the same; only the field lane differs, so the
// tile's facade is written again and no plot changes, and nothing is laid out on the CPU.
//
// What the CPU still does per edit: keeps the roads' input keys and boxes (FCSRoadBuildingInputs, as before), samples the roads that came
// (their boxes, NoteRoad), turns the boxes of what changed into candidate tiles, lists the base plots in them, and starts the derive and the
// scan. CityEditGpu P8 (the user, 2026-12-03: the buildings wait for the roads, no second scan after the map): a build that may change the
// roads starts them once its road map is written (CSRoadMapGpu.h: a build in tiles' batch stage, a whole build's replace, the splines making
// no road): what starts meanwhile (a new base's derive of every plot, a relayout's rows) is held and merged, the rows and tiles each once,
// and goes as one derive and one scan with the latest build's inputs. A build that fails before its map leaves them held for the next one
// that writes it; a new base drops them (its own derive covers every plot). The plots read their roads from that map (above, Obstacles), so
// a new base's layout waits too (made with its build, started when the map is written: its base pass and R0 read it); a build that comes
// while one waits lays the base out afresh from its own inputs (the one held never starts: the map it would read may not hold the roads it
// was packed from). Every build hands the plots its map and the prefabs' table, each prefab of the network given its id by the map first.
// The air blocks read the same map (step 3: the scan takes it with its inputs, FLotsPrintInputs::Roads).
// While they wait no reslot starts (it keeps the roads as R0) and the ground is not written (it follows the plots). A whole build that
// changes no road does not wait; a build in tiles that changes none comes to its batch stage at once. When both have landed (in order):
// the plots that came back replace what it held of those base plots, the tiles the scan listed are written from them (their CPU plots,
// LotState->TileLots, thrown away and made again: the interaction data), a batch at most, nearest the camera first, each with the air blocks
// the scan listed for it (CityEditGpu C2), and the ground written once no tile is left. It hashes nothing, compares nothing and lays
// nothing out.
//
// Numbers (Palmsland: ~23 k plots, ~6.2 k roads): a row (a candidate address; more rows than plots: room for the maps' slots) 128 B of base,
// 144 B of its columns, 3 x 112 B of the current set, and what a relayout reads (CSCityLotsLayoutGpu.h) 48 B of slot, 144 B of candidate and
// 16 B of registry; R0, a copy of the road map's records (784 B a road: Palmsland ~4.7 MB, copied at each packing) and the grid the map had
// then (~1-1.5 MB, held until the next packing); the layout's inputs and their grids besides. A road drag derives the few hundred plots
// within reach (a thread group each, 16 of its threads a column each), reads back about 336 B a plot asked for, and scans the tiles round
// them; a map stroke lays out again the sides within reach and reads back 16 B a row that changed. Measured on Palmsland (2026-12-07, the
// road map read against the stretches it replaced, three sessions each): R0 4.7 MB (the stretches, their grid and their R0 were 9.9 MB); a
// drag's build about 0.07 ms of derive on the GPU, the base pass 0.05 ms, the scan 0.02 ms, the map's write 0.01 ms (the stretches' upload
// and regrid, 0.6 ms a build, gone); a drag's latency the same (about 0.5 s); at load about 0.8 ms more of derive and base pass, once.
// Nothing in it blocks. An edit's derive and scan start once its road map is written (above): in tiles 1 to
// 3 frames after the edit (its detection's round trip), in a whole build once its geometry is back, at once when no road changed; a new
// base's layout too. A derive works out the chords of the few records round each plot itself (no table of them), the prefabs' table (16 B
// a prefab) going up with it (the air blocks' candidates work out the chords of the records round each block themselves).
//
// Limits and pitfalls:
//  - At most LotsMaxObstacles obstacles over a plot's strip: past it, the plot stays as the base has it (counted, FLotsDerived::Overflows,
//    and logged). So too past what the derive looks at (CSCityLots.usf's LOTS_MAX_*, the GPU rules of 2026-11-24): its strip's first 16
//    cells each way (and of an interior row's, a bucket's first 8192 items the street pieces' grid holds), 65536 reserved plots; the first
//    16 of the road map's cells each way round the strip grown by the reach, a bucket's first 8192 items the map's grid holds, a record's
//    prefab in the table. The first LotsMaxPaths paths (SetPaths, logged);
//    LotsMaxRadius tiles round a tile and a tile's first 65536 rows a fingerprint sums (past them a term of the cut; the radius logged). A
//    street piece is binned in 512 cells each way at most: every bucket of its rows, none lost. 1D dispatches wrap past 65535 groups.
//  - Float on the GPU: positions relative to Origin (a whole number of 64 m pages, so that terrace and field cells line up exactly);
//    the plots that come back are within about a millimetre of the CPU's doubles. The base itself is written from what came back too.
//  - The table is kept through a new base (only a new tile size resets it): a scan of every tile then writes only what changed. A derive or
//    scan of an older base lands on nothing; the tiles it listed are written again from the current plots.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGpuDirty.h"
#include "CSCityGrid.h"
#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSCityManualLots.h"

class FRDGBuilder;

namespace CSRoad
{
class FRoadMapGpuData;
}

namespace CSCity
{
class FTerraceFieldGpu;
class FFacadeFieldGpu;
class FBuildingMapsGpu;
class FLotsGpuData;
struct FFacadeCellsIn;
struct FGroundPath;
struct FAirLotsPlan;

// A reserved plot's kind (CityEditGpu wave 8 L8, at the top of this file): a street's (in the base, cut only) or a building's placed by hand
// (in no base, cut only). The shader's LOTS_RESERVED_* (the head row's y).
enum class ELotsReserved : uint8 { Street, Building };

// What a base plot can come to (pieces), the columns a plot is worked in, the obstacles round one at most, and a building tile's lanes.
inline constexpr int32 LotPieces = 3;
inline constexpr int32 LotColumns = 16;
inline constexpr int32 LotsMaxObstacles = 256;
// The paths the derive keeps a plot off at most, the tiles round a tile a fingerprint looks at (the shader's LOTS_MAX_PATHS, LOTS_MAX_RADIUS).
inline constexpr int32 LotsMaxPaths = 4096;
inline constexpr int32 LotsMaxRadius = 16;
inline constexpr int32 LotsLanes = 2;
enum class ELotsLane : uint8 { Lots, Field };
// The obstacles' grid (the shader's LOTS_GRID_*): the city's grid cells (32 m, CSCityGrid.h) hashed into 512 x 512 buckets.
inline constexpr double LotsGridCellCm = GridCellCm;

// What the derivation keeps to (cm), fixed with the base.
struct FLotsGpuSettings
{
	// A piece narrower or shallower (its shallow side) than these is left out.
	double MinWidth = 400.0;
	double MinDepth = 200.0;
	// Kept between two pieces of one base plot.
	double Gap = 200.0;
	// How far in front of its base front a plot's columns look for the road it faces: the deepest a plot can be and a setback.
	double FrontReach = 4300.0;
	// The deepest a plot can be (the grids its pieces are binned in are sized by it).
	double Deepest = 4000.0;
	// The width LayoutLots weighs a slanted back by (Frontage - Gap).
	double SlantWidth = 1400.0;
	bool bPlinth = false;
	// CityEditGpu wave 9 L8, an interior row's (CSCityLotsInterior.h): how far in front of its front its columns look (it never comes forward),
	// and the steepest its pieces' backs may slant (LayoutLots' slants are a quarter apart, 1.5 at most; 0: rectangles). The widest a street
	// plot can be along its road (the frontage, or the building maps' widest size): the street pieces that cut the interior's are binned with
	// room for it.
	double InteriorReach = 500.0;
	double InteriorSlant = 0.0;
	double Widest = 2400.0;
	// CityEditGpu wave 12 D6a (at the top of this file, Projected): how far a piece's edge is pushed on to a setback line at most (a Gap and Lots'
	// least depth: the user's answer 1), and the widest an interior plot's diagonal can be (the records are binned with room for it; the rows
	// whose records a row's stage 2 reads lie within it twice, an interior row's reach and twice what the records are grown by, of its own).
	double ProjectReach = 1200.0;
	double InteriorDiagonal = 6000.0;
};

// Where the network's building tiles are: squares of the world from its origin, TileCm wide (CSCityGrid.h), a world point's tile
// floor(World / TileCm), as ACSRoadNetworkActor's TileOf has it.
struct FLotsTileFrame
{
	// World cm; a whole number of 64 m pages: what the GPU passes work relative to.
	FVector2D Origin = FVector2D::ZeroVector;
	double TileCm = 25600.0;
	// The tile Origin is in, and how far into it Origin lies (cm, each in [0, TileCm)): a point P relative to Origin is in tile
	// OriginTile + floor((P + OriginInTile) / TileCm), worked out in floats as exactly as P is small, however far Origin is from the world's.
	FIntPoint OriginTile = FIntPoint::ZeroValue;
	FVector2D OriginInTile = FVector2D::ZeroVector;
	// How many tiles from its base plot's tile a piece can land.
	int32 Radius = 1;

	// Origin and TileCm, and the tile Origin is in from them.
	void Place(const FVector2D& InOrigin, double InTileCm)
	{
		Origin = InOrigin;
		TileCm = FMath::Max(InTileCm, 1.0);
		OriginTile = TileOf(Origin);
		OriginInTile = Origin - FVector2D(OriginTile) * TileCm;
	}
	FIntPoint TileOf(const FVector2D& World) const { return FIntPoint(FMath::FloorToInt32(World.X / TileCm), FMath::FloorToInt32(World.Y / TileCm)); }
	// A tile's square of the world.
	FBox2D TileBox(const FIntPoint& Tile) const
	{
		const FVector2D Min = FVector2D(Tile) * TileCm;
		return FBox2D(Min, Min + FVector2D(TileCm));
	}
	// What the GPU passes take of it (the shaders' LotsTileFrame and LotsTileOrigin, LayoutTileFrame and LayoutTileOrigin, AirTileFrame and
	// AirTileOrigin): OriginInTile and 1 / TileCm, and OriginTile.
	FVector4f GpuFrame() const { return FVector4f(float(OriginInTile.X), float(OriginInTile.Y), float(1.0 / FMath::Max(TileCm, 1.0)), 0.0f); }
	FIntVector4 GpuOrigin() const { return FIntVector4(OriginTile.X, OriginTile.Y, 0, 0); }
};

// A plot as the GPU gave it back, and the building tile it is in (the GPU's word).
struct FLotPiece
{
	FLot Lot;
	FIntPoint Tile = FIntPoint::ZeroValue;
	// Its flags (the shader's LOTS_PIECE_*): bit 0 the base plot as it is, 1 on a terrace, 2 cut, 3 behind a cut, 4 too many obstacles.
	// CityEditGpu wave 12 D6a (at the top of this file, Projected): 5 moved (an edge cut or pushed); then a bit an edge (front, back, left,
	// right) each of 6-9 on a setback line, 10-13 pushed, 17-20 cut; 14-15 its fallback level; 16 crowded (its stage 2 read more neighbours
	// than it holds, or a bucket's items were cut: nothing pushed).
	uint32 Flags = 0;
};

// A new base back from the GPU (FLotsGpu::LayOut, Relist): the rows with a plot, each with its base tile (the GPU's word), and what the layout
// counted. Or part of it laid out again (FLotsGpu::Reslot, bPartial): the rows that came to have a plot or another one (Rows) and those left
// with none (Gone); bOverflow: more changed than its list had room for (LandLayout takes none of it, FLotsGpu::Relist reads every row back).
struct FLotsLaidOut
{
	uint32 BaseSerial = 0;
	// False: not read back (no row has a plot).
	bool bRead = false;
	bool bPartial = false;
	bool bOverflow = false;
	TArray<TPair<int32, FIntPoint>> Rows;
	TArray<int32> Gone;
	FLotsLayoutStats Stats;
};

// The current set as a render command takes it (FLotsGpu::CurrentSet, on the game thread): LotPieces pieces a row, each 7 uint4 as
// CSCityLots.usf's LotsWritePiece writes them (corners, middle and front, sizes, heights, drops and id, (tile, corners, flags)); a piece of no
// plot all 0. Origin: where its points are relative to.
struct FLotsCurrentSet
{
	FVector2D Origin = FVector2D::ZeroVector;
	TSharedPtr<FLotsGpuData> Data;

	// Render thread: the buffer and its rows (as many as it has room for, the rows written since all 0); false while there is none. Taken
	// afresh each time: a new base is a new buffer.
	bool Get(TRefCountPtr<FRDGPooledBuffer>& OutDerived, uint32& OutRows) const;
};

// A derive landed: the base plots asked for (their indices in the base), each with its pieces.
struct FLotsDerived
{
	uint32 BaseSerial = 0;
	TArray<int32> Lots;
	TArray<TArray<FLotPiece, TInlineAllocator<LotPieces>>> Pieces;
	// False: not read back (the pieces are then none: the caller keeps what it had).
	bool bRead = false;
	int32 Overflows = 0;
};

// CityEditGpu P8: where the plots take their roads from (at the top of this file, Obstacles): the road map's records (CSRoadMapGpu.h), each
// road's centre curve as the map's chords; Clearance by the map's prefab id: x how far an obstacle's box reaches round its chord (half the
// prefab's default width and half its setback), y half its setback (in the obstacle's fingerprint, and what a front with none in front in the
// base keeps from it), z half its default width, w 1 for a prefab the road assets do not know (no obstacle; else 0); ReachMax the most of x.
// No map: no road.
struct FLotsRoadSource
{
	TSharedPtr<const CSRoad::FRoadMapGpuData> Map;
	TArray<FVector4f> Clearance;
	float ReachMax = 0.0f;
};

// What a scan's pass reads (the current set, the base's tile index, the field), as the game thread had it when the scan started.
struct FLotsPrintInputs
{
	TSharedPtr<FLotsGpuData> Data;
	TSharedPtr<FFacadeFieldGpu> Field;
	FIntPoint OriginFieldCell = FIntPoint::ZeroValue;
	int32 Radius = 1;
	uint64 LotsSeed = 0;
	uint64 FieldSeed = 0;
	// What the air blocks' passes take of the plots besides (CSCityAirLotsGpu.h): the frame, the settings, the reserved plots as the derives
	// keep from them (packed), and the field's manual buildings after them (CityLotEdit: read on the GPU, CSCityManualLots.h).
	FLotsTileFrame Frame;
	FLotsGpuSettings Settings;
	TArray<FUintVector4> Reserved;
	TSharedPtr<FManualLotsGpu::FRender, ESPMode::ThreadSafe> Manual;
	// CityEditGpu P8 step 3: the roads' source as the scan started (FLotsGpu::SetRoadSource): the air blocks read its map.
	FLotsRoadSource Roads;
};

// A polygon (world) grown by GrowBy as the plots' reserved rows have it (LOTS_RESERVED_STRIDE rows: the corners' count and Kind (an
// ELotsReserved for the plots' rows), then eight corners relative to Origin; past eight corners, the smallest box round it); false and nothing
// added for fewer than three corners.
bool PackPolygonRows(const FPolygon& Polygon, double GrowBy, const FVector2D& Origin, TArray<FUintVector4>& Out, FVector2D& OutRelMin, FVector2D& OutRelMax, uint32 Kind = 0);
// The cells (LotsGridCellCm) a box relative to the origin takes, a bound: one more each way than its cells.
int32 LotsGridCells(const FVector2D& RelMin, const FVector2D& RelMax);
// CityEditGpu wave 12 D1: whether the derives seat their pieces (CSCity.LotsSeatInDerive; at the top of this file, Seat).
bool LotsSeatInDerive();
// CityEditGpu wave 12 D2: whether the base is decoupled from the roads (CSCity.LotsBaseDecoupled; at the top of this file, Decoupled).
bool LotsBaseDecoupled();
// CityEditGpu wave 12 D3: whether the interior layer follows the facing map (CSCity.LotsFacingField; at the top of this file, Facing).
bool LotsFacingField();
// CityEditGpu wave 12 D6a: whether a decoupled base's plots are projected onto the roads' setback lines, the street layer none
// (CSCity.LotsProjectToRoads; at the top of this file, Projected).
bool LotsProjectToRoads();
// CityEditGpu_Plan.md item 17: whether a decoupled facing base lies only over the cells the building maps paint (CSCity.LotsBasePaintedOnly; at
// the top of this file, PaintedOnly).
bool LotsBasePaintedOnly();

// One network's plots on the GPU (above). Game thread, but for what its commands do on the render thread.
class FLotsGpu
{
public:
	FLotsGpu(const FLotsTileFrame& Frame, const FLotsGpuSettings& Settings);
	~FLotsGpu();

	// The base laid out on the GPU from Inputs (CSCityLotsLayoutGpu.h, packed with room for the maps' slots; the road source and reserved plots
	// set first, which its base pass keeps each plot's columns among) and the building maps Maps (null: none painted): Inputs.NumAddresses rows,
	// each a plot or none, the rows by tile within TileRect (the base tiles the anchors' inputs reach, inclusive; a plot past it is listed under
	// the nearest edge tile). Once, right after this is made. Landed (game thread) gets each row's base tile; LandLayout then takes them in.
	// CityEditGpu wave 9 L8: with Interior (PackInteriorLayout, CSCityLotsInterior.h), the interior layer's rows come first (its NumAddresses of
	// them: NumInteriorRows) and the street layer's after them, each laid out on its own into the one base. CityEditGpu P8: OutStart given, the
	// job is made now (with what goes up with it and what it is laid out from) and its start (its render command and the city's writes) handed
	// back for the caller to make (a base that reads the road map starts once the map has its build's roads).
	void LayOut(const TSharedRef<FLotsLayoutInputs>& Inputs, const TSharedPtr<FLotsLayoutInputs>& Interior, const FIntRect& TileRect, const TSharedPtr<FBuildingMapsGpu>& Maps,
		TFunction<void(FLotsLaidOut&&)> Landed, TFunction<void()>* OutStart = nullptr);
	// CityEditGpu wave 9 L8: the street layer as LayOut's Inputs was packed (PackLotsLayout's OutPlaces): each anchor's input key, line and place
	// in the order they were packed, PackedAddresses of the addresses they took (Inputs.NumAddresses has room past them for anchors to come), and
	// what they were packed with. What Reslot lays out again from. Right after LayOut.
	void SetStreetTable(TConstArrayView<uint64> Keys, TConstArrayView<FRoadLine> Lines, TConstArrayView<FLotsAnchorPlace> Places, uint32 PackedAddresses, const FLotSettings& LotSettings,
		double Vacancy, const FLotsLayoutPlace& Place, double SlotRoom, double SizeCap);
	// Laid out again in part (at the top of this file): CityEditGpu wave 9 L8, the anchors Came (their input keys and lines, a line a reference)
	// at rows and addresses of their own, those Gone (by key) emptied; where the building maps changed, the anchor sides within reach of
	// WorldBoxes (64 at most; more: their union) of both layers, from Maps as they are now. With Roads and Reserved (the streets' reserved plots:
	// what is there now; needed with Came or Gone), the street layer packed afresh, every street side within reach of what changed since it was
	// last packed laid out again too (R0 from then on); without, laid out from what it was laid out from last. Room for the rows that can
	// change. False, nothing started: no base landed yet, or nothing to lay out; bNoRoom: no room for Came (the caller lays the base out
	// afresh). Landed (game thread) gets the rows that changed; LandLayout takes them in.
	bool Reslot(TConstArrayView<uint64> CameKeys, TConstArrayView<FRoadLine> CameLines, TConstArrayView<uint64> Gone, const TArray<FRoadLine>* Roads, const TArray<FPolygon>* Reserved,
		TConstArrayView<FBox2D> WorldBoxes, const TSharedPtr<FBuildingMapsGpu>& Maps, TFunction<void(FLotsLaidOut&&)> Landed, bool& bNoRoom);
	// The most rows a relayout over WorldBoxes can change: those of every anchor whose box, grown by three side reaches, meets one (its own
	// sides' and those that give way to them or they to).
	int32 RelayoutBound(TConstArrayView<FBox2D> WorldBoxes) const;
	// Every street row's columns kept again among R0 and the reserved plots the street layer was packed with, and the whole registry read back
	// (a relayout whose list ran out of room): lands as a layout.
	void Relist(TFunction<void(FLotsLaidOut&&)> Landed);
	// A layout's rows replace what was held; part of it laid out again moves the rows that changed between base tiles. False: nothing taken in
	// (another base's, not read, or a relayout's list overflowed: Relist).
	bool LandLayout(const FLotsLaidOut& Result);
	// A row's base tile (false: no plot).
	bool BaseTileOf(int32 Row, FIntPoint& Out) const;
	// A number of this FLotsGpu's alone, never 0 and never another's (a process-wide count): a new base is a new FLotsGpu.
	uint32 BaseSerial() const { return Serial; }
	// The rows (a candidate address each, fixed with the base: the current set has room for them) and those with a plot (once landed); the
	// interior layer's rows, the first of them (CityEditGpu wave 9 L8).
	int32 NumRows() const { return Rows; }
	int32 NumBaseLots() const { return NumLots; }
	int32 NumInteriorRows() const { return InteriorRows; }
	// Tests (CityEditGpu wave 12 D6a-3): the street layer's table, its anchors a reference each (SetStreetTable, Reslot; projected: none); whether
	// the derives project (SetDecoupled).
	int32 NumStreetAnchors() const;
	bool IsProjected() const { return bProjected; }
	// The rows with a plot of a base tile, every one of them, and every base tile with plots (once landed).
	void BaseLotsIn(const FIntPoint& Tile, TArray<int32>& Out) const;
	TArray<int32> BaseLots() const;
	void BaseTiles(TArray<FIntPoint>& Out) const;
	// Every base tile grown by as far as a piece can land from it (Frame.Radius tiles), in the world: where every piece is. None until landed.
	const FBox2D& BaseWorldBounds() const { return BaseBounds; }
	// The current set, to be read on the render thread (FLotsCurrentSet::Get).
	FLotsCurrentSet CurrentSet() const;
	// CityBitmapLayout_Plan.md step 2: the drawn shapes' pool as a write of the plots' buildings takes it (CSCityFacade.h's FFacadeCellsIn), its
	// storeys StoreyHeight cm each (the derives'), read on the render thread as it is when the write's passes run.
	FFacadeCellsIn CellsSource(double StoreyHeight) const;
	// CityLotEdit: a count of the passes that may have written the current set (a layout, a reslot, a relist, a derive), each counted when it is
	// started: whoever reads the current set on the GPU after a change reads it again (the plots' handles, CSCityLotHandles.h).
	uint32 CurrentSerial() const { return CurrentWrites; }

	// The obstacles: a road (its input key; its centre line, world cm) noted, or noted again, or taken away: its box alone is kept (the roads
	// themselves come from the road map, SetRoadSource); the reserved plots (each of its kind) and the paths, all of them, each derive. Each
	// road and street's reserved plot that came or went is what changed round it for the next reslot (Reslot).
	void NoteRoad(uint64 Key, TConstArrayView<FVector> Points);
	void RemoveRoad(uint64 Key);
	void SetReserved(TConstArrayView<FPolygon> Plots, TConstArrayView<ELotsReserved> Kinds);
	void SetPaths(TConstArrayView<FGroundPath> Paths);
	// CityLotEdit: the field's manual buildings (CSCityManualLots.h; null: none), which every derive and the air blocks' passes read on the GPU as
	// reserved plots of buildings placed by hand, after those SetReserved packed (a pass turns the table's slots into their rows, grown by half a
	// Gap as PackPolygonRows grows the CPU's): nothing the CPU packs or hashes for them. What changed comes as the boxes the field tells
	// (ACSCityFieldActor::ManualLotsChanged, a FieldChanged's).
	void SetManual(const TSharedPtr<FManualLotsGpu>& InManual) { Manual = InManual; }
	// CityEditGpu P8: where the jobs started from now on take the roads from (FLotsRoadSource; every build sets it). A base's table only grows
	// (an entry that changed lays the base out afresh).
	void SetRoadSource(FLotsRoadSource&& Source);
	// CityEditGpu wave 12 D2 (at the top of this file, Decoupled): bOn, every derive from now on seats its pieces on Ground (the snapshot's
	// terrain as it is now, the kit's plinth; in place of the street layer's Place) and leaves out the street rows SetHidden names whose roads
	// have left their fronts; CityEditGpu wave 12 D6a, with bProject (the network's: CSCity.LotsProjectToRoads and a base over an area) it
	// projects (at the top of this file, Projected); CityEditGpu_Plan.md item 17, with bPaintedOnly too (the network's: the base lies only over
	// painted cells) its pushes sweep over no cell with nothing painted (at the top of this file, PaintedOnly). Every build sets it. SetHidden:
	// the rows of the street layer's anchors Gone (input keys: those gone since its last reslot; none once a reslot starts, which empties them).
	void SetDecoupled(bool bOn, const FLotsLayoutPlace& Ground, bool bProject, bool bPaintedOnly);
	void SetHidden(TConstArrayView<uint64> Gone);

	// Derives the base plots Lots (rows) again (bBase: with the base pass, which also keeps each plot's columns and fingerprint; LayOut's
	// keeps them), sited on Terraces (TerraceStep cm a level), their heights from the storeys BuildingMaps give them (StoreyHeight cm a storey;
	// null: none painted), among the obstacles as they are now; bSeat (CityEditGpu wave 12 D1, LotsSeatInDerive): each piece seated where it
	// now stands (at the top of this file, Seat), on the ground of the street layer's Place (SetStreetTable; decoupled, SetDecoupled's: with
	// it the derive's LOTS_DECOUPLED 1 permutation). The street layer's rows first, then the interior layer's (cut by the street pieces as they
	// then stand); what comes back lists them in that order. CityEditGpu wave 12 D6a: decoupled with CSCity.LotsProjectToRoads, projected (at the
	// top of this file, Projected): the street rows' pieces none, the interior rows' worked out in two stages, the first over the interior rows
	// of the base tiles ProjectRing round theirs too. Landed (game thread) gets what came back; with no plots it is called before this returns.
	void Derive(TArray<int32>&& Lots, bool bBase, const TSharedPtr<FTerraceFieldGpu>& Terraces, double TerraceStep, const TSharedPtr<FBuildingMapsGpu>& BuildingMaps,
		double StoreyHeight, bool bSeat, TFunction<void(FLotsDerived&&)> Landed);
	// CityEditGpu wave 12 D6a (at the top of this file, Projected): how many base tiles round a row's lie the rows whose pieces' stage 2 reads its
	// pieces' records, and those whose records its stage 2 reads (each other's neighbours): the ring of rows a projected derive's stage 1 takes
	// round the rows asked for, and what a caller's ring of rows derived again round a change grows by.
	int32 ProjectRing() const;

	// A scan's inputs (the tiles' pass, AddLotsPrintPass).
	FLotsPrintInputs PrintInputs(const TSharedPtr<FFacadeFieldGpu>& Field, uint64 LotsSeed, uint64 FieldSeed) const;

	// Tests: the base as the GPU holds it, read back (waits for the GPU): the plots of its first RowsToRead rows (all of them by default), by id
	// (with OutRows, CityEditGpu wave 12 D3: each one's row, a plot of an id two rows have in row order).
	TArray<FLot> ReadBaseForTest(int32 RowsToRead = MAX_int32, TArray<int32>* OutRows = nullptr) const;
	// CityBitmapLayout_Plan.md step 1. Tests: the drawn shapes' pool (CSCityLotCells.h) replaced by Words (none: no pool), and each of PlotRows'
	// base rows given the shape at Refs' (0: none), on the GPU (waits for it; a derive after reads them); the pool as the GPU holds it, read
	// back (waits for the GPU), with the cut shapes the derives wrote.
	void AttachCellsForTest(TArray<uint32>&& Words, TConstArrayView<int32> PlotRows, TConstArrayView<uint32> Refs);
	TArray<uint32> ReadCellsForTest() const;
	// Tests (CityEditGpu wave 12 D3): the interior layer as its layout takes it (CSCityLotsInterior.h: its facing layer's tiles, its anchors'
	// room; null: none).
	const FInteriorLayout* InteriorForTest() const { return InteriorInputs ? InteriorInputs->Interior.Get() : nullptr; }

	const FLotsTileFrame& GetFrame() const { return Frame; }
	const FLotsGpuSettings& GetSettings() const { return Settings; }

private:
	const FLotsTileFrame Frame;
	const FLotsGpuSettings Settings;
	const TSharedRef<FLotsGpuData> Data;
	// What the city's write pump counts a derive on its way by.
	const TSharedRef<FFacadeGpu> InFlight;
	const uint32 Serial;
	inline static uint32 LastSerial = 0;
	uint32 CurrentWrites = 0;
	int32 Rows = 0;
	int32 InteriorRows = 0;
	int32 NumLots = 0;
	// The rows with a plot by base tile, each row's (MIN_int32 both ways: none); the world's box round where their pieces can be.
	TMap<FIntPoint, TArray<int32>> ByTile;
	TArray<FIntPoint> RowTiles;
	FBox2D BaseBounds = FBox2D(ForceInit);
	void GrowBaseBounds(const FIntPoint& Tile);
	// What the base was laid out from last, for laying parts of it out again: the inputs (the street layer's and the interior layer's), the
	// tiles its rows are listed by, the reserved plots the street layer was last packed with (packed, as the base pass keeps the columns among
	// them, as R0 the roads); whether its rows landed.
	TSharedPtr<FLotsLayoutInputs> LayoutInputs;
	TSharedPtr<FLotsLayoutInputs> InteriorInputs;
	FIntVector4 IndexRect = FIntVector4(0, 0, 1, 1);
	TArray<FUintVector4> BaseReserved;
	int32 NumBaseReserved = 0;
	bool bLanded = false;
	// CityEditGpu wave 9 L8: the street layer's table (Reslot): each anchor by its input key (a line a reference: its line and place), the anchor
	// table's rows and the addresses free (first, count), the rows the last reslot emptied (free from the next), the rows in the table, the
	// addresses past those given, the addresses there are; what it is packed with; the last reslot's serial.
	struct FStreetAnchor
	{
		FRoadLine Line;
		FLotsAnchorPlace Place;
	};
	TMap<uint64, TArray<FStreetAnchor>> StreetAnchors;
	TArray<int32> FreeStreetRows;
	TArray<FUintVector2> FreeStreetAddresses;
	TArray<FLotsAnchorPlace> EmptiedStreet;
	int32 NumStreetRows = 0;
	uint32 StreetAddressHigh = 0;
	uint32 StreetRoom = 0;
	FLotSettings StreetSettings;
	double StreetVacancy = 0.0;
	FLotsLayoutPlace StreetPlace;
	double StreetSlotRoom = 0.0;
	double StreetSizeCap = 0.0;
	uint32 ReslotSerial = 0;
	// CityEditGpu wave 12 D3: the serial the facing layer's tiles were last traced again with (its anchors' A2.z; never 0).
	uint32 InteriorReslotSerial = 0;
	// CityEditGpu wave 9 L8: what changed since the street layer was last packed (world boxes; past 64, the box round them all), for the next
	// reslot to lay out again round: each road noted or taken away (each road's box by input key) and each street's reserved plot that came or
	// went (the streets' as last set: each one's corners' hash, sorted, and box).
	TArray<FBox2D> ChangedSincePack;
	TMap<uint64, FBox2D> RoadBoxes;
	TArray<TPair<uint64, FBox2D>> StreetReserved;
	void NoteChanged(const FBox2D& Box);
	// The reserved plots and the paths as the derives take them (packed); the field's manual buildings (SetManual).
	TArray<FUintVector4> ReservedRows;
	int32 NumReserved = 0;
	TSharedPtr<FManualLotsGpu> Manual;
	TArray<FUintVector4> PathRows;
	int32 NumPaths = 0;
	// CityEditGpu P8: the roads' source (SetRoadSource).
	FLotsRoadSource RoadSource;
	// CityEditGpu wave 12 D2: decoupled, the ground the derives seat on, and the street rows hidden while their roads have left (ascending);
	// CityEditGpu wave 12 D6a: whether the derives project (SetDecoupled); CityEditGpu_Plan.md item 17, whether their pushes keep off the cells
	// with nothing painted (SetDecoupled, projected only).
	bool bDecoupled = false;
	bool bProjected = false;
	bool bPaintedOnly = false;
	FLotsLayoutPlace SeatGround;
	TArray<uint32> HiddenRows;
};

// Render thread, in a scan's graph (FGpuDirtyScanDesc::AddPass): the building tiles' fingerprints and payloads (the pieces in each).
void AddLotsPrintPass(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers);

// Render thread, in a scan's graph before AddLotsPrintPass: the air blocks of the tiles scanned (CSCityAirLotsGpu.h) against the roads (In.Roads'
// road map, CityEditGpu P8 step 3) and the current set, summed into the tiles' fingerprints, their list read back with the scan's
// (Buffers.ExtraOut).
void AddLotsAirPasses(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, const FAirLotsPlan& Plan, TConstArrayView<FGpuDirtyCandidate> Candidates,
	const FGpuDirtyPassBuffers& Buffers);
}
