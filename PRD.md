# scav

scav is a statechart toolkit: a C++ library for loading, laying out, drawing and inspecting Harel statecharts, with a C ABI and a CLI on top. This document describes what we want scav to be and how we plan to build it. The code records what exists today; §14 summarizes the gap, and §15 lists what we haven't decided.

## 1. What scav is for

We want a statechart toolkit that works well as-is and is easy to take apart.

- **A straightforward imperative API over one columnar data model** (§5). The model holds the raw source, the parsed statements, the chart, layout geometry and draw output. A program can read, replace or augment any of it between phases: load, layout, draw, render (§4.1).
- **Drawing as primitive draw commands** (§9). Drawing produces a `DrawList` of simple primitives. An application can filter, restyle or extend it before a backend turns it into SVG, ImGui calls or anything else.
- **Tools that skip layout.** A code generator or a runtime-table emitter reads the loaded model directly and never runs layout or render.
- **Output pinned to source.** Every geometry row and draw primitive traces back to the entity it came from, and every entity to its source line and column (§5.2). An editor can jump from a pixel to the text, and a diagnostic can point at the drawing.
- **Usable as-is.** Out of the box, scav authors and renders statecharts the way PlantUML, Mermaid or elkjs do, but with better drawings, faster, and either native or in the browser through wasm.
- **Live.** Fast enough to redraw while a statechart runs, so a debugger can highlight the active states, machines and transitions as they change (§10).

### 1.1 Layout first

Layout is most of the work, and it comes first. If scav's drawings aren't clearly better than PlantUML's and ELK's, the ergonomic API isn't worth building. The API and the model's mutability are deliberately behind layout (§14).

Existing tools draw hierarchical statecharts badly. Their failures cluster on transitions that cross state borders. We use ELK's terms for these: a **short hierarchical edge** crosses one border, and a **long hierarchical edge** crosses more than one.

**ELK**
- ELK's default hierarchy handling, `SEPARATE_CHILDREN`, silently drops an edge that skips a containment level. `ElkGraphImporter.importFlatGraph` has an `if` with no `else`, so the edge gets no route and no warning.
- The alternative, `INCLUDE_CHILDREN`, is "generally a little bit buggy" according to ELK's maintainer (eclipse-elk#891).
- It lays the whole subtree out as one run. That loses per-subtree `direction` (elkjs#26) and `aspectRatio` (elk#773), and `topdownLayout` throws when combined with it.

**PlantUML**
- PlantUML lays out each composite state separately, through Graphviz `dot` clusters. It attaches a transition that leaves a composite afterwards, with no say in where either end sits.
- It cannot express a transition from a composite's second or later concurrent region to a state outside the composite.

**Others:** Mermaid documents the limitation, itemis CREATE removed its auto-layout, and Stately treats layout as a non-goal. We found no published statechart layout algorithm.

**scav's approach (§8).** Split every hierarchy-crossing transition at each border it crosses, joining the pieces at a port on the border. Each submachine can then be ordered and sized on its own, while long hierarchical edges stay drawn and correct. A search over whole-chart choices sits on top, scored by one cost function.

## 2. Principles

These six shape every part of the design.

1. **Few platform dependencies.** The core needs a C++20 compiler and its standard library. Everything else is pinned by the build, or optional (§13.2).
2. **Careful use of the standard library.** Use the parts that cost nothing. Avoid the parts that trade performance for convenience: exceptions, RTTI, iostreams' global objects, locale-dependent formatting, node-based containers in long-lived data (§13.1).
3. **Native, DLL and wasm.** The same core builds into a native application, into a shared library behind a C ABI, and for `wasm32-wasi` (§4.4, §11).
4. **Columnar storage.** Data lives in flat columns indexed by entity id. Anything is found by index rather than by walking an object graph (§5.1).
5. **Aggressive multithreading.** Work goes to one process-wide thread pool, and the first free thread takes the next piece. Layout's search is built to fan out across it (§8.11, §12).
6. **Good L1 cache use.** Records are compact: each field gets the smallest type its range needs, with little padding, and hot loops read contiguous memory.

## 3. Non-goals

- **A runtime.** scav doesn't dispatch events or execute a chart, and it has no notion of a triggering event. For live highlighting, the host decides what is active and tells scav (§10).
- **Semantic validation.** scav checks structural integrity only (§5.5). It doesn't check reachability, determinism or ambiguity.
- **Owning appearance.** scav owns geometry and the draw-command vocabulary. What a chart looks like belongs to the application. scav ships a reference appearance that an application can use or replace (§9).
- **An interpreter in the core.** Scripting belongs to applications (§7.2).
- **Other formats in the core.** Converters to and from SCXML or PlantUML are tools built on the toolkit, as code generators are.
- **Incremental or edit-stable layout.** Every edit lays the chart out again from scratch, and a small edit may produce a very different drawing (§8.2).

## 4. Architecture

scav is a toolkit, not a framework. It owns the data model, the layout, and the few vocabularies that layout and drawing must agree on. The application owns appearance, composition and the render loop.

Two questions guide what scav takes on:

- Does this describe the format, or the reference implementation? If it describes the reference implementation, it is that implementation's documentation, not a contract, and callers should be able to pass their own values.
- Is it a helper or a framework? A helper is a function the application calls. A framework is a function that calls the application. scav ships helpers.

Named appearance slots, priorities between contributions, retained fade timers and reserved depth bands all failed these questions: each named a decision the application makes better in one line of its own code.

scav owns these contracts: the data model and its columns (§5); the layout that writes geometry columns (§8); the `DrawList` type that builders and backends share (§9); space requests, the only way content affects layout (§7.1); and text metrics, so a builder and a backend compute identical numbers (§8.7). It also ships optional, replaceable pieces it does not own: shape and interior helpers, a reference `DrawList` builder for standard statechart appearance, and an SVG backend.

### 4.1 Pipeline

Load, layout, draw and render read and write one shared columnar model (§5.1). The application measures content into space requests before layout:

```
load     bytes -> model                          authored columns, source spans
app      content -> space requests               measured with scav's text metrics
layout   model + space requests -> geometry columns
draw     model columns -> DrawList               app builder, or scav's reference builder
render   DrawList -> SVG, GPU calls, ...         app backend, or scav's SVG backend
```

Between any two stages the application can read the model, replace columns, or add its own. A code generator can stop after load and emit code straight from the model (§7.2). Because the source text and AST live in the same model, every layout and drawing output traces back to a source line and column (§5.2).

Layout is font-blind and appearance-blind: it consumes extents and constraints, never content. It writes derived columns only and never touches authored data. Layout and everything after it is a deterministic function of its inputs (§12).

### 4.2 Libraries and applications

| Library | Holds | Links |
|---|---|---|
| `libscavcore` | model, columns, string pool, builder, validation, `.scav` parser and printer, JSON dump, loader | — |
| `libscavlayout` | space requests, layout stages, routers, cost, search, trace | core |
| `libscavdraw` | `DrawList`, text metrics, helpers, reference builder | core |
| `libscavsvg` | `DrawList` → SVG | draw |

A library links nothing above it, and `libscavdraw` does not link `libscavlayout`: a builder reads geometry columns and does not care who wrote them. A CI check enforces both. An ImGui backend is planned as its own library (not built yet), because it needs the host's ImGui context.

Applications consume the libraries and live outside `src/`, so none becomes a privileged layer:

- `scav`, the CLI (§4.3);
- `scavview`, a native viewer that embeds Lua so users can script appearance without rebuilding (not built yet; §7.2);
- yours. A game's AI editor might link core, layout and draw, write a builder that also draws threat radii, and write its own backend, with no change to scav.

### 4.3 The CLI

The CLI's main user is a build system: `render` in a docs pipeline, `fmt --check` and `check` as pull-request gates, `deps` so a diagram cannot go stale.

| Verb | Does |
|---|---|
| `render` | chart → SVG |
| `fmt` | canonical print in place; `--check` gates (§6) |
| `check` | structural validation (§5.5) |
| `deps` | the document network as a make/ninja depfile, so editing an included chart re-renders its includers |
| `dump` | the model as JSON; `--layout` adds geometry, `--hash` the structural digest (§12), `--trace` layout's decisions (§8.13) |
| `trace` | a binary trace file as the same JSON |
| `selftest` | this toolchain's layout hashes against the embedded goldens (§12) |

Verbs that lay out share one set of options: profile, pins that fix a layout decision by hand (§8.12), search depth, thread count.

### 4.4 Platforms

scav aims to build three ways from one source tree:

- Native: static libraries with an installed CMake package, linked into an application.
- Shared: `libscav`, one shared library (a DLL) holding core, layout, draw and SVG, exporting exactly the C functions the ABI description lists (§11). Language bindings load it.
- WebAssembly: core, layout, draw and SVG for `wasm32-wasi`, single-threaded. A browser host renders the `DrawList` itself or calls the SVG backend (§11).

Native and shared builds work today on macOS, Linux and Windows. The WebAssembly build is not built yet.

The design keeps all three open. The libraries need only a C++20 compiler, a subset of its standard library (§12), and the OS thread API. Threads go through a shim with pthreads, Win32 and null backends chosen at build time; the null backend runs every shard inline for wasm, with output byte-identical to the pool's. Every load and parse entry point accepts bytes, so nothing requires a filesystem (§11), and the font's metrics are compiled in (§9).

## 5. Data model

### 5.1 Entities and columns

The model is flat arrays of plain records linked by integer ordinal, not an object graph. An id such as `StateId` is an index into its array, and ids are global across every document, so a transition's endpoints are plain `StateId`s even across files.

The entity arrays are `states`, `submachines`, `transitions`, `includes` and `attrs`. A submachine is one region of a composite state; a state with more than one is concurrent. Beside the entities the model keeps its source: documents, statements, comments and the source bytes (§5.2).

A record holds fields and nothing else: text as a `StrRef` (offset and length into a string pool), a one-to-many link as a `Span` (offset and length into a shared id array), a parent as an id, and `stmt`, `inst` and `live` for provenance (§5.2, §5.4) and liveness. An inverse relation, such as a state's incoming transitions, is a scratch index rebuilt on demand. A many-to-many relation is a row that is itself an entity: `Transition` is the join table between states.

Ids are append-only. Deleting an entity tombstones it (`live = 0`) and never reuses its id, so data keyed by id stays valid. Liveness belongs to the entity, and every column parallel to it shares the one flag. A tombstone keeps its slot in its parent's span, so span walks skip dead ids. Compaction is an explicit step that renumbers. Spans must be contiguous, so a non-tail insert rebuilds the shared id array; at 2k states that array is about 8 KB, cheaper to rebuild than an indirection that every read would pay for.

The model holds three classes of data:

| Class | Written by | Saved | Storage |
|---|---|---|---|
| authored: entities, extension columns | loader, builder, plugins | yes, as text (§6, §7) | columnar POD |
| derived: geometry (§8.3) | layout only | no | columnar POD, hashed (§12) |
| scratch: name indices, in/out edges, depth | anyone | no | any container |

A derived column carries a flag (§7), and nothing writes one out, so a stale geometry snapshot can't survive a save and be trusted. Canonical orders compare name bytes, never ids or interning order.

One model is one document network rooted at one document. Unrelated charts go in separate models.

scav aims for a model the application can read, augment or replace between any two phases: load, add columns or entities, lay out, change space requests, lay out again, draw. Each phase reads the model and writes its own columns, and the next phase doesn't care who wrote them, so an app can substitute its own output for any phase.

In C++ the model is a public struct, the builder appends every entity kind, and apps register columns. There are no delete or compact functions yet. The C ABI exposes less (§11): a binding can load text, read counts, hashes, diagnostics and columns, run layout, and run the reference builder and SVG backend. It can't read an entity row, build or edit a model, register a column, resolve a path, or validate. These gaps are known, and they wait behind layout quality.

### 5.2 Source pinning

Every entity, diagnostic and drawn primitive traces back to the source bytes that produced it, by following columns:

```
Prim.origin -> entity -> StmtId -> Statement.src -> bytes, and Statement.doc -> file
               entity -> InstId -> Include       -> which instantiation, and its host
```

No context object, side table or callback is involved. That is why the source lives in the model instead of being discarded after parsing.

- Source is stored normalized (LF, no BOM, NFC), and spans index the normalized bytes, so a line and column are the same on every platform. Both are derived on demand; columns count codepoints.
- A statement's span covers the whole construct. Comments are attached to statements with their position: leading, trailing or own line.
- An attribute carries its own statement, not its subject's, so a diagnostic about `@doc` points at `@doc`.
- Decoded strings live in a separate pool from source bytes, because a decoded literal is not a span of any file.
- Code-built entities have no statement. scav aims to clear a statement's span when its entity is edited, so mapping goes quiet rather than pointing at stale text (not built yet).

A diagnostic carries a source span when it fires before entities exist and an entity otherwise; printing `file:line:col` walks the entity to its statement. Each `DrawList` primitive's `origin` names the entity it draws (§9), and the SVG backend writes it as a class. An editor follows the chain from a clicked box to its line, or from a line to the primitives to highlight.

### 5.3 Semantic neutrality: no runtime, no events; fork and join

scav models structure, not behaviour. The core has no events, triggers, guards or actions. A transition carries an opaque label, and whatever runs the chart decides when it is taken. Event lists, guards and actions are extension data (§7).

The state kinds are normal, initial, final, choice, junction, fork, join, history and deep history. A transition is internal, local, external, or has no kind written. Kinds are structure, and layout draws them differently (§8.9).

Fork and join are where scav is most tempted to have an opinion. The model holds a fork or join pseudostate and ordinary transitions; arity is the count of incident transitions. How a partly deactivated fork exits or resets differs between dialects, and scav decides none of it. It must still draw every such topology, and it can, because each is a pseudostate plus transitions. The bar is a fixed-size box from the profile (§8.12), thin across the flow, the same for two branches as for five.

### 5.4 Addressing

A state path is `/`-separated and submachine-qualified:

```
On/Ready/Online      plain
On:1/Idle            submachine by ordinal, when On has more than one
On:main/Idle         submachine by name
wifi/On/Ready        into an included document, through its alias
```

- The first segment resolves innermost-outward from the statement's submachine, taking the nearest match; later segments descend. This is ordinary lexical scoping.
- The outward walk stops at the document's own root, so an included document means the same thing wherever it is included.
- Unnamed pseudostates are `$initial`, `$final`, `$history` in the API and diagnostics, ordinal-suffixed past the first. The format reaches them through `*`.
- Each `*` endpoint creates its own pseudostate in the submachine where the statement appears, so two `trans * -> X` are two initial arrows.

`include "dock.scav" as dock` creates a state named `dock` whose submachine is the included document's root. `dock/On/Seated` is then an ordinary path, and alias uniqueness is the ordinary duplicate-name check. The included chart's label and chart-level attributes land on that root submachine. Documents are linked, not flattened: layout sees one containment tree.

A file included twice is parsed once and produces two sets of entity rows, laid out separately. Each row carries `stmt`, the authored construct, and `inst`, the instantiation. Editors and diagnostics read `stmt`, a renderer tinting included documents reads `inst`, and layout reads neither. Include cycles are an error. An include names a path, not a content hash, because `.scav` files live in version control.

Paths break on rename. Renaming belongs to an editor that rewrites every reference.

### 5.5 Validation

Validation is structural. It checks what layout relies on when it reads ordinals unchecked:

- no dangling ids, no missing required id, no reference to a tombstone;
- both sides of containment agree, and every state's parent chain reaches a root, so a cycle is a finding rather than a hang;
- every column covers its entity array;
- names are unique within a submachine and contain none of `/ : $ @`;
- at most one initial pseudostate per submachine.

The loader reports include cycles and unresolvable paths against source. Layout checks the profile and space requests on entry. There are no per-kind degree checks and no reachability; "a fork has one incoming transition" is a dialect rule for a plugin. The CLI validates after loading; `scav_layout_run` trusts its chart, and validation isn't in the C ABI yet (§11).

## 6. The .scav format

`.scav` is a terse block-structured language, LL(1) and whitespace-insensitive:

```ebnf
chart      := 'chart' ident [ string ] block
block      := '{' [ item ( ',' item )* [ ',' ] ] '}'
item       := include | state | submachine | trans | attr
include    := 'include' string 'as' ident
state      := ('state'|'s') ident [ state_kind ] [ string ] [ block ]
submachine := ('submachine'|'m') [ ident ] [ string ] block
trans      := ('trans'|'t') [ trans_kind ] endpoint '->' endpoint [ string ] [ block ]
attr       := '@' key [ '=' value ] | '@' ident '{' [ entry ( ',' entry )* [ ',' ] ] '}'
entry      := ident [ '=' value ]
value      := string | '[' [ string ( ',' string )* [ ',' ] ] ']'
endpoint   := '*' | seg ( '/' seg )*
seg        := ident [ ':' ( ident | digit+ ) ]
key        := ident [ ':' ident ]
ident      := [A-Za-z_][A-Za-z0-9_]*
string     := '"' char* '"' | '"""' rawchar* '"""'
state_kind := 'normal'|'choice'|'junction'|'fork'|'join'|'history'|'deephistory'
trans_kind := 'external'|'internal'|'local'
```

```
chart vac "robot vacuum" {
  include "dock.scav" as dock,
  state Off "powered down",
  trans * -> Off,
  trans Off -> On "POWER_ON",
  state On {
    @nav { uses_lidar, follow_walls = "false" },
    submachine main {
      state Idle,
      trans * -> Idle,
      trans Idle -> dock/On/Seated "battery low",
    },
    submachine aux { state Sweep, trans * -> Sweep },
  },
}
```

- Every statement starts with a keyword, so dispatch is one token.
- States directly in a block belong to an implicit unnamed submachine. `submachine` is written only for a second one, or to name one.
- `,` separates every list, statements included, so a block reads on one line.
- The positional string is the label. `*` is initial as a source and final as a target.
- `s`, `m` and `t` abbreviate the long keywords for drafting.
- Only `chart include state submachine trans external internal local` are reserved.
- `//` to end of line is the only comment.

A model always prints to the same bytes. Canonical form spells keywords long, sorts attributes by key, uses list, flag and namespace-block forms whenever they apply, puts a trailing comma exactly where a block breaks, and breaks lines to a column budget. The chart block always breaks, so an edit is never a whole-file diff. Blank lines are kept, as one bit per statement, because grouping is how an author records source order. Structure is never reordered (§8.12).

There is one printer, and it always reconstructs; untouched source bytes are not a shortcut, since two equal models from differently formatted files would then print differently. `scav fmt --check` keeps a repository canonical (§4.3). The printer reads the parsed statements, which keep what canonical form needs and a `Chart` has resolved away. Printing from a `Chart`, which an editor needs, is not built yet; it adds one rule, root-absolute endpoint paths.

`scav dump --json` is an output-only projection, not a format: it has no comments and no canonical form. A program that returns the chart was rejected as the format: it can't be diffed, reading it means running it, and it may not terminate.

## 7. Extensibility

Extension data lives in the model, not in application-side tables. Every entry point then takes one model and no context pointer, and an extension column's lifetime is locked to its entity array, so an ordinal into it can't dangle.

There are two forms, and both round-trip, including data this build doesn't understand:

- An extension column is dense and typed: one value per entity, described by a registered `ColumnDesc` (name, entity kind, value kind, size, alignment, flags). It is a byte array with a stride; the host casts. Use it for data most entities have, such as event lists.
- An attribute is sparse and a string: `@key = "value"` on any entity. Use it for rare annotations.

On disk, everything is attributes; `.scav` has no column syntax and there is no binary model format. A column is a runtime projection that a plugin fills from its own attributes or importer, so an unknown attribute prints back as text and an older build can't strip a colleague's data. Layout never reads extension data. The `scav:` namespace is reserved for keys core understands. Because a misspelled key is otherwise silent, scav aims to offer an opt-in check against known keys (not built yet).

### 7.1 Space requests

Space requests are the only way content affects layout. They answer one question: what geometric problem can only layout solve? There are three, none about appearance:

```cpp
struct BoxSpace {     // per state and per submachine: interior room
  int32_t min_w;
  int32_t h_before, h_after;   // height above and below the submachine area
  int32_t w_before, w_after;   // width either side, between those two
  uint32_t ruled;              // bit k: band k has a drawn inner edge
};
struct PathClear { int32_t src, dst; };   // per transition: straight run at each end for a glyph
struct PathBox { TransId subject; int32_t w, h; uint32_t order; };  // rects slid along a route
```

The four `BoxSpace` fields are bands: strips of a state's interior the app reserves for its own content, such as a header. Layout writes each band's rect, and the app draws inside it; layout never learns what a title is. `ruled` marks the bands whose inner edge the app draws as a line, so an inner loop (§8.9) may end on it. Each `PathBox` comes back as a placed rect, typically a label, which may exceed its request.

Every band is an obstacle, because an app reserves room only for what it draws there. No route enters a band, no label overlaps one, and no port sits on a face a band lines. An app that lines every face still gets a drawing, with the crossing counted as a violation (§8.10).

Requests must be a pure integer function of the model, the profile and scav's text metrics (§8.7). Each length lies in `[0, COORD_MAX/4]` (§8.3), since sizing adds requests together. Layout rejects bad input with a diagnostic, never a clamp, and hashes the tables (§12), so `int32_t(w * 1.15f)`, which changes under FMA contraction, fails a golden instead of drawing something else.

The reserved box and the drawn box need not match. Protected decoration is reserved, then drawn inset, with badges in the margin. A non-rectangular outline is reserved as its bounding box. Layout consumes only rects. Placing a detached note with a leader line is a fourth problem, left until a chart needs it.

### 7.2 Helpers, plugins, scripting

scav ships functions the application calls, never machinery that calls the application. `libscavdraw` has optional pure helpers: rect subdivision and nine-way alignment, label line splitting, arrowheads, and the reference builder as per-kind emitters (`emit_state`, `emit_route`, `emit_label`, …) that take a depth, so an app calls the ones it wants and adds its own primitives (§9).

A plugin is a library the application links. There is no plugin ABI, registry or dynamic loading. A plugin may register columns, import and export its own format, validate its own semantics, contribute space requests and builder functions, and read the model for code generation. Two planned plugins test the boundary (not built yet): one for a hierarchical state machine runtime, with event columns and handler attributes, and one for SCXML, with executable content, import and export. If one needs a scav change the other doesn't, the boundary is wrong. The cost is that a plugin can't add appearance to an app that doesn't call it.

Scripting is also the application's; the core carries no interpreter. We want the viewer to embed Lua for scripted appearance (not built yet). A script host that feeds layout must be sandboxed and deterministic, with no hash-order iteration, no random numbers and no float formatting.

## 8. Layout

Layout is an isolated static library with an imperative entry point. It reads the model, the space tables (§7.1) and a profile (§8.12), and writes derived geometry columns, never authored data. It is a pipeline of stages, each a pure function of its inputs. A search (§8.11) runs the pipeline many times with different choices and keeps the drawing that costs least, so a stage proposes and the cost decides. The scale target is 2,000 states, 5,000 transitions and nesting depth 16.

1. **decompose**: split transitions into per-frame segments (§8.3).
2. **order**: rank and order each frame (§8.4).
3. **size**: size boxes, pack, assign coordinates (§8.5).
4. **route**: draw each segment orthogonally and join the pieces (§8.6).
5. **label**: place path boxes along routes (§8.7).
6. **cost**: score the drawing (§8.10).

### 8.1 What a good drawing is

A statechart's lines carry meaning: a line crossing a border means entering or leaving that state. A drawing can score well and still say something false, so these properties come first. Most are built into the stages. The rest are counted as Tier 0 violations or priced in Tier 2 (§8.10). Each defect found on a rendered page becomes a one-element test chart (§8.14).

**Lines say what they mean**
- A route crosses a state's border only to enter or leave that state. It never passes through a state or region that encloses neither of its ends.
- A transition between concurrent regions is one direct arrow. It crosses their divider once, square to it (§8.8). scav draws topology, not execution paths.
- A transition's kind is visible. An external one crosses its source's border; an internal or local one doesn't, and an internal self-loop sits inside its state (§8.9).
- An inner loop ends on a drawn line: the state's border, or a band edge the application draws.

**Every line can be followed**
- No two route ends share a point on a box. Seats on one face sit a line of text apart, and so do parallel lanes.
- Two transitions never share a run, except where they fan in or out at one pseudostate. Nothing pulls routes into a trunk.
- A route keeps clear of every border it runs along, so it can't be mistaken for one.
- A route never doubles back on itself, and crosses itself only where there is no way round.
- Every route meets its box square, with a straight run long enough for its arrowhead.
- A route that crosses states bends in their lowest common ancestor or in an end's own machine, not inside a state it only passes through.

**Labels belong to their lines**
- A label sits a fixed distance from its own line, the same for every label.
- Its own line is the nearest, by at least a line of its text.
- No label sits over a state, a route or other text.
- A label stays inside the innermost state that holds both ends of its transition.
- When there is no clean spot, a label that collides beats a label that is detached.

**Shape follows the flow**
- A straight line beats a kinked one. States joined within a column share a centre line.
- A state sits toward the face its port takes, and an end leaves through the face the flow runs through.
- A composite's contents face its outside connections.
- A start dot sits beside the state it enters, on the side that shrinks the drawing, never between two other ends on that face.
- Hubs grow so their neighbours can form a ring. Long chains fold and snake rather than draw a strip.
- A move that shortens routes or shrinks the canvas at no other cost is always taken.
- A drawing is no larger than its content needs, at an aspect a page can take without rotation.
- No box is narrower than its text.
- Where layout has a free choice, source order becomes reading order.
- Instances of one included document draw alike where that costs nothing.

**Content inside a state is an obstacle like any other.** A header, a description band or any rectangle an application reserves keeps the same spacing as a sibling state. No kind of internal geometry is a special case.

**Layout always produces a drawing.** Where a property can't be met, the drawing still comes back, with the violation counted.

### 8.2 Whole re-layout, fast

Every edit lays the whole chart out again from scratch. Layout output depends only on its inputs: the model, the space requests (§7.1) and the profile (§8.12). There is no warm start, no prior layout as an input, no incremental path, and no cache kept between runs.

A small edit may give a very different drawing, and that is acceptable. Stability across edits is not a goal. Incremental layout gives worse drawings, because each edit inherits choices made for a chart that no longer exists, and the reader re-reads the drawing after an edit anyway. It would also make a drawing depend on edit history.

Speed is what makes iteration work. scav aims to lay out a chart at its scale target (2k states, 5k transitions, nesting depth 16) fast enough to iterate on, with one default. A quick preview followed by a slow "real" layout would redraw the chart differently and make the user re-learn it, so the fix for slow layout is faster layout. That default is the `fast` search schedule (§8.11).

The thread count and the memos change wall-clock time and nothing else. A memo stores a stage's result keyed on every value the stage reads, so a hit returns exactly what the computation would. The search's budget is counted in work, never in time; a smaller budget (the `fast` schedule, §8.11) runs the same stages and objective and stops sooner.

When layout makes a defensible choice the author dislikes, the author pins it with a hint (§8.12). Layout does not remember what it drew last time. Live highlighting (§10) redraws over a layout that does not move, so layout speed bounds the edit loop, not a debugger's frame rate.

### 8.3 Coordinates, decomposition, and what layout writes

A *frame* is one submachine's interior, laid out as its own graph. The decompose stage splits every transition at each state border it crosses and ends each piece, a *segment*, on a *port*: a point on that border. Every segment then lies in one frame, and long hierarchy-crossing edges become a matter of ordering ports along each side of each compound state. A divider between regions counts as one border (§8.8).

A deep transition gets one port per crossed border, so it constrains every frame between its ends and pulls on its whole ancestor chain. That is why a port needs no weight.

A segment end is a port, the endpoint's box, or the endpoint's inner face, and the segment records which. An inner-face end occurs when the endpoint encloses the frame without its border being crossed: an internal or local transition, or a non-external one whose target encloses its source (§8.9). Every self-transition is one segment in its state's parent frame. An external one is routed there; an internal or local one is drawn in the state's loop room (§8.5).

A polyline crossing 15 borders is hard to read. We want a builder to be able to draw such a transition as a pair of tagged off-page connectors instead, as UML and SDL do, without layout knowing. Layout would only have to leave it unrouted, which cannot be requested yet.

Coordinates are `int32` on a grid of 1/16 point, the unit the C ABI uses (§11). The domain is symmetric, ±(2^19 − 1), so negation, `abs` and mirroring cannot overflow. It is sized so that degree-3 products of coordinates fit in `int64`. That gives these rules:

- Intersection tests compare signs of `orient2d` and never construct the point or multiply two determinants.
- Widen to `int64` before multiplying.
- Layout validates the domain on entry in every build.

A 2,000-state chart with real text uses about a third of the domain. If real charts outgrow it, the grid coarsens rather than the type widening. Frames are laid out locally and one final pass makes everything root-absolute.

Layout's output is derived columns (§5.1), never serialized, so writing them does not affect round-tripping. This list is the output ABI:

| Column | Per | Holds |
|---|---|---|
| `scav.geom.state` | state | box |
| `scav.geom.state_before`, `_after`, `_lead`, `_trail` | state | band rects (§7.1) |
| `scav.geom.state_loop`, `_loop_place` | state | loop room and its placement |
| `scav.geom.sub` | submachine | submachine rect |
| `scav.geom.route`, `.point` | transition | route points |
| `scav.geom.port`, `.portslot` | transition | port slots: position, face, border depth |
| `scav.geom.chart` | chart | bounds of everything drawn |
| `scav.geom.inputs`, `.gen` | chart | input digest, generation counter (§12) |

Layout owns the `scav.geom.` names and refuses a run, changing nothing, if an application registered one with another shape.

Stages pass plain-data intermediates that never cross the ABI. Each stage is its own translation unit, so a unit test builds its input by hand without running earlier stages. A stage reads the model only for what the model stores; anything an earlier stage computed travels in the intermediate. No stage reads the clock, the environment, a global or a thread id, and layout never touches a string or a font.

### 8.4 Ordering

Frames are ordered independently, which makes the frame the unit of parallel work. A *rank* is one layer of a frame's layered graph. By default ranks are columns that proceed left to right, so `rank_sep` is a horizontal gap and `node_sep` a vertical one. An orient pin, which the search also tries, turns a frame's ranks to run down (§8.12).

The order stage ranks by longest path, chains multi-rank edges through bend nodes, and orders each rank by median sweeps. Median is a 3-approximation; barycenter has no constant-factor bound. Global sifting finds 5–10% fewer crossings but costs `O(|V||E|)` per pass, too much for a flat 2,000-state frame. Cycles are broken by depth-first walks. On a flat chart a reversed edge can span a thousand ranks, so Eades–Lin–Smyth greedy removal is the intended fix (not built yet).

Each connected component of a frame is laid out separately and the components are packed (§8.5), so unconnected states do not stack in one column.

Ports are nodes in their frame's graph, so port order needs no second algorithm. A *face* is one side of a box. On the two borders where ranks start and end, a port is a source or a sink. On the other two, a port takes the rank of the state it joins and stays out of the sweeps. The state a port joins is placed toward the port's face. An end pin or a facing pass picks the face, and the search tries the others. A port on an owning state's border keeps to its region's share of it, so a route into a region crosses no divider.

An edge label between ranks widens the gap it crosses, so ordering reads the space tables too: a label wide enough to set a rank gap must be known before ranks have coordinates. An edge spanning several gaps is charged once, to the widest. A label dummy node would also order labels within a gap, but doubles every rank.

The layered crossing count is only a proxy. Pairs sharing an endpoint count as uncrossable but may cross once seated on different faces; a fold (§8.5) cuts rank runs, so a rank gap is not a channel; pairs in different frames are not counted. Ordering knows no extents or faces, so any better objective here would still be a proxy. Instead the search moves states between ranks, reverses edges and turns faces, and scores the whole drawing (§8.11).

### 8.5 Sizing and packing

Sizes go bottom-up and positions top-down, in a fixed number of passes. A leaf growing one unit resizes every ancestor, and nothing remembers the previous run (§8.2).

A frame is as wide as the sum of its ranks' widest nodes and as tall as its tallest rank, plus the gaps (Castelló et al., JGAA 2002). Coordinates across ranks come from Brandes and Köpf (read the erratum, arXiv:2008.01252); along ranks, separation on an integer grid with acyclic constraints is longest path and needs no solver. States joined by an edge within one column share a centre line, so that edge is straight.

A composite's interior holds its four bands (§7.1), the packed submachines and the loop room, with `sub_sep` between a band and any contents. Its size is at least the space request's `min_w`, the profile's minimum for its kind, and what its route ends need. A `pad` ring surrounds the interior. A bare pseudostate gets no ring, since a route attaches to the box and padding would stop arrows short of the mark. The kind minimum is a floor, so a space request always wins, and a builder reserves only for what it draws.

A *seat* is where one route end meets a face, and seats sit a line of text apart. A `Normal` state with more route ends than its box seats takes `ceil(ends / 4)` seats per face; a grow pin sets the counts directly.

The *loop room* holds a state's internal self-transitions. It sits at either end of one face, eight placements in all, chosen by a loop pin or the search. Loop legs end only on a drawn edge: the border or a ruled band. The room is a wall to other routes.

Packing uses LR-rectpacking (Domrös et al., IVAPP 2021) for a frame's components, a fold's pieces and a state's sibling submachines. Each rect goes in one of four places relative to its predecessor, so packing preserves order and the geometry is a function of that choice list. The target width comes from the area and an aspect ratio, either the profile's or the owner's hole. The search tries both, and decides whether compaction runs. A packing that leaves the coordinate domain never displaces one that fits.

A component whose every edge ends on ports of one face is *held* to that face. If the packing leaves it off that face, it moves to the front of the order (leading face) or the back (trailing face), and the frame packs again. If one is still off, the frame packs once more with each held component placed against its face: a leading rank face starts a row or a subrow of the first block, a trailing one ends its row, a leading cross face stays in the first row and a trailing one in the last. Two components held to one face then never share a row along it, so no port is level with a state behind another one. On a trailing face it sits at the far end of its cell, and moves with that face when its region grows to a sibling's size. So a state reached only across its frame's border sits against the face its port is on: flush on a cross border, `box_clearance` away on a rank border, or `rank_sep` plus the label's width when that leg carries a label. Once every frame is placed, a held component slides along its face the least way that levels its ports with the states outside that its routes reach, so those routes can run straight. It keeps `node_sep` from the other nodes on that face; where no level start is free, it takes the free start nearest one.

A start dot takes the rank before the state it enters. Where that state takes other arrivals from the same rank, the dot sits outside them, before all or after all, and off the state's centre on its side. An end pin on the start arrow at the state's leading cross face (the top when ranks run right, the left when they run down) seats the dot across instead: in the state's rank, `node_sep` before it. The search prices the two.

A long rank run grows without bound, and nesting multiplies it. So each frame running across is laid out both whole and *folded*, its run cut into packed pieces, and the one that scales better wins unless a fold pin decides. A cut never separates a pseudostate or port from the state it joins.

Layout is bottom-up rather than top-down. Top-down layout's size approximation is unsolved by its own authors, its per-level scaling breaks segments at ports, and it excludes hierarchy-crossing edges. Deep charts get small on a fixed page; the output is a zoomable canvas.

### 8.6 Routing

Routing draws each segment (the part of a transition inside one submachine, §8.3) as an axis-aligned polyline, once per frame (one submachine's coordinate space). Placed boxes are obstacles, so a route through a box is impossible rather than penalized.

#### The search graph

scav routes on an orthogonal visibility graph: lines through obstacle edges and route ends, cut where an obstacle blocks them. The graph grows with the distinct rows and columns boxes use, not with box count, and packed boxes share them, so the full graph is cheap at the scale of one frame. A sparser graph, such as Hegemann and Wolff's channel-representative graph (GD 2023), waits for a chart that needs it.

Bends are priced inside the shortest-path metric by the separated graph of Wybrow et al. (Diagrams 2012): each vertex has a horizontal and a vertical copy, joined by an edge weighted with the bend penalty, one `rank_sep`. Plain A* then minimizes length and bends together, so bend-heavy routes are never generated. An end with a fixed direction starts or finishes only in that plane. A turn at an end or a corridor waypoint costs slightly less than one elsewhere, so of two equal paths the search turns where the route already turns, not mid-channel. A route keeps its direction through the waypoints of its corridor (§8.4); searched piece by piece, routes spiked out to a waypoint and back.

#### Clearance

Clearance is a bumper, not a penalty. Each obstacle blocks the graph as its rect grown by `box_clearance`, so the clearance holds by construction and a test can assert it. Pricing flush lanes was tried first; it needed a constant tuned against the bend penalty and was only probably right.

A route keeps one `pad` from every border it runs along. Nested borders sit `pad` apart, so a route nearer than that reads as another border. Three values derive from the profile (§8.12), and `scav dump` reports each:

- `border_band`, `max(pad, 1)`: the band either side of a border that a parallel route keeps out of.
- `route_clearance`, `node_sep / 3`: the room between routes, between seats, and from a seat to its face's corner.
- `box_clearance`, the larger of the two: the bumper on every box and band.

Sizing reserves this room (§8.5). Where two boxes still seal a channel, the net is re-seated: routed once more without bumpers, and reported rather than failed. A state's bands (room an app reserves inside it, §7.1) are walls; a net they seal off crosses one square, and the cost counts it (§8.10).

A route never leaves its frame's region, so a per-frame obstacle set is sound: every frame a transition passes through belongs to an ancestor of one of its ends (§8.3), and a state enclosing the region is one the transition is drawn inside (§8.9). The second leg of an out-and-back route searches with the first closed, so a route crosses itself only where no way round exists. A missing anchor, an unreachable end and a graph over budget are three distinct failures; a failed net is drawn straight, and Tier 0 (the cost's hard violations, §8.10) counts it.

#### Where an end sits

A seat is where a route meets a box. The search runs between ring points `box_clearance` off the face, and the last leg is emitted, so every route meets its box square.

The face is chosen by separation: the end leaves on the axis along which the other end lies farther outside the box, ties going to the layering axis. Distance to a point on the face was rejected because it charged an exit for its run along the face. So an end leaves through the face the flow runs through, and a fork bar's long faces become its attachment faces without the router knowing what a fork is. The face is also a search dimension (§8.11). A rule choosing both faces as a pair from two rects made the corpus worse: a straight corridor or an L's face may be blocked or wanted by another net, which only the search can price.

Along the face an end sits at the other end's projection, kept off the corners. Four passes then adjust seats, in order:

1. Reface: a disc or diamond meets a route only at a face's midpoint, so where an arrival and a departure want one midpoint, one direction moves face.
2. Align: a net between two parallel faces with overlapping runs is seated on one coordinate, one straight segment rather than a jog. A net between perpendicular faces has its ends moved along their faces until its corner clears both boxes, one bend rather than a jog or a turn back.
3. Spread: no two ends share a seat, because two arrowheads on one point hide which route is which. Ends are ordered by travel direction through the face, so a round trip is two parallel lines.
4. Separate: seats sit a line of text apart where the face holds them, evenly where not, repeating until nothing moves.

A seat whose far end cannot follow, such as a straight leg to a level port, keeps its point. After routing, ends that shared a point are re-seated by the way their routes actually leave, so their legs do not cross. A departure pushed to a corner is re-searched from each free ring point on its face with all other routes shut, so it cannot buy length with a crossing.

An outer self-loop is a net naming its state at both ends, on the face its state uses least, seated after the four passes. The run between a loop's ends is an occupied span, where no other end is seated; a seat inside one moves to its face's nearest free position. scav aims to give its label room of its own (not built yet).

A port slot, where a route crosses a state border (§8.3), slides level with the next point across the border unless that lands it near a corner, band, slot or divider. Slots are fixed before any frame routes, so both frames meeting at one agree. An end naming no box may carry a stub, a straight leg that fixes its direction.

#### Nudging

Routes are searched one at a time, so several can share a run. A lane is a set of parallel segments under a gap apart and overlapping along their axis; nudging spreads lanes one axis at a time, per frame and then chart-wide, moving only segments with a neighbour at each end.

The only crossing a lane's order controls is a member's leg landing inside another member's extent; each such incidence votes for the order that avoids it. The order is a linear extension of the votes by Kahn's algorithm, lowest key first, or the fewest-contradiction insertion where votes cycle. Members sit at integer offsets `k * gap`. The result has the fewest crossings the order controls and no added bends.

Members whose nets coincide to an end form a bundle and move as one. Nothing pulls a route toward a trunk: a detour costs length on every glance, for a merge the reader may not notice.

A move is taken only when known good: everything it drags stays in the region and off boxes and bumpers, keeps its direction, and gains no new shared run. A bundle moves whole or not at all. A lane with no room stays stacked, because a drawing that overlaps a box is worth less than one that scores badly.

#### Closing empty lane room

Sizing reserves lane room before any route exists (§8.7), so it reserves for every edge that may turn. After routing, the reclaim closes the part of each lane room the routes left empty. It removes a slab across the frame's owner and moves everything beyond it in: states, route points and port slots. The owner shrinks, and each owner up the chain closes what the one inside it gave up, so a state pushed off its frame's face by unused lanes ends up against it.

A slab is cut only where nothing loses its spacing. The frame's states keep their order and `node_sep`. Lanes keep `box_clearance` from boxes and walls and the lane pitch from each other. An end leg the slab shortens keeps `box_clearance` and its `path_clear`. A route segment that spans the slab runs across it, so it only shortens, and no owner shrinks below its least size. The reclaim runs in every candidate, so the cost (§8.10) scores the drawing that ships, and the search's lower bound counts the room as closable (§8.11). A profile's `lane_reclaim` of 0, `--no-reclaim` on the command line, skips it.

#### The router interface

Routers are swappable inside the library. A router is pure in its input, reentrant, keeps no global state, runs concurrently and does not throw. Its name and version are hashed inputs (§12). It is an abstract base class, since the C ABI names routers by string (§11). Two exist: the orthogonal router and `straight`, the reference for the endpoint contract.

Congestion routing is not built, since nothing measured needs it. If a chart does, the design is PathFinder's history cost (McMurchie and Ebeling, FPGA 1995) with a double-buffered history map and a fixed iteration count.

### 8.7 Text and labels

#### Measurement and metrics

The application measures its own content and fills the space tables (§7.1); scav supplies the font metrics. Measurement, the reference builder and the backend share one metrics implementation, scav's by default, so they cannot disagree about a string's width. A shaping engine replaces it for all three or not at all.

There are three coordinate spaces, each converted in one place:

| Space | Unit | Used by |
|---|---|---|
| font design units | 1/`units_per_em` em | the metrics helper only |
| layout grid units | 1/16 pt | the model, layout, `DrawList` |
| output units | SVG user units, pixels | the backend only |

A string's width is `ceil_div(sum(advance_funits) * font_size_grid, units_per_em)`, accumulated in `int64` and divided once. It rounds up, because a box narrower than its text is a drawing that lies. `font_size_grid` is the profile's font size in grid units, called the em below. No float crosses the ABI. A line's height is `ceil_div(font_size_grid * k_num, k_den)`, from the profile's line-height ratio rather than the font's vertical metrics, which disagree with each other by 10–20% within one font.

Font size is a profile field (§8.12); changing it re-lays out the chart, because integer rounding is nonlinear. Em-relative coordinates were set aside: everything would have to be em-relative, and still would not scale exactly.

Wrap width is an input. Layout never re-wraps text, which avoids a height → width → placement → height fixpoint. Line breaks are the author's, so identifiers break at semantic boundaries and line counts stay fixed when the font size changes.

#### Fonts

scav bundles one static monospaced font and reads advances from `hmtx`, never from `glyf` or `CFF`. An application can pass its own TrueType bytes to `scav_metrics_create`. The font is an input to the layout hash, so changing it changes the output. The `numberOfHMetrics` tail rule applies the last record's advance to every later glyph, which is how monospaced fonts store advances. Kerning is ignored: for Latin text it only narrows, so boxes err wide, and the SVG backend emits `font-kerning: none` to match. A missing glyph is an error, not a zero-width advance.

Right-to-left and complex scripts are not supported yet; Arabic widths are not sums of per-codepoint advances. Measurement is a separate entry point that returns plain data, so a deterministic shaping engine (hamza or HarfBuzz) can replace it without touching layout. Bidi reordering would stay in measurement and rendering, and mirroring would be an output transform: lay out left to right, mirror x, flip anchors and arrowheads.

#### Room for labels

A transition's label is a path box, a space request (§7.1) that rides the route. Its size is an input to the order stage, and its position is an output of the route stage.

- **Length.** A transition's minimum length is `max(geometric minimum, sum of its path boxes' widths)`. Rank separation grows to fit the widest label crossing each rank boundary, the gap between two adjacent ranks.
- **Owner.** A label belongs to its transition's lowest common ancestor, the lowest submachine holding both ends. Its width is charged to that frame's rank boundary, and placement uses only the legs (straight pieces of the route) drawn in that frame. Between two regions of one state no such submachine exists, so the middle segment takes the charge and placement may use any leg.
- **Reservations.** The router has only the space sizing leaves it, so the size stage reserves `lanes × line height` at each rank boundary where routes turn, so lanes can sit a line of text apart, and `leader + box height` beside each end of a labelled leg, for the anchored label. When the fold (§8.5) cuts a rank run and packs the pieces, a label's width charge rides the new piece's leading edge so the packing cannot drop it.

These reservations cost canvas on purpose; the search (§8.11) looks for arrangements that need less, and after routing the lane room routes left empty is closed (§8.6).

#### Anchored placement

A label carries a leader: an invisible segment of fixed length from a point on its own route to one of eight attachment points on its box, the corners and side midpoints. Corners matter because a label hung off a bend belongs on the diagonal. The leader is half an em, derived rather than set in the profile. A label's distance from its line tells a reader which line it belongs to, so that distance is fixed rather than searched, and every label in a drawing sits the same distance from its line.

Placement is greedy candidate matching after Kakoulis and Tollis; the general problem is NP-hard. Boxes go in transition order, and a later box on one transition sits further along the route than the one before. A box's candidates are every slide position along each eligible leg, in steps of half the box height, times four leader directions, times eight attachment points. The winner is the lexicographic minimum of:

1. the `label_near` shortfall (§8.10), so a box moves to the far side of its leg or to another leg rather than read as a neighbour's label;
2. the Manhattan distance from the box's centre to the midpoint of the route's longest horizontal leg, so a label already clear stays put;
3. leg, attachment point, leader direction and slide, to break ties deterministically.

Every candidate must lie inside the innermost state enclosing both ends of its transition, and must not overlap its own route or the states the route leaves and enters by. The strict tier also requires it to clear every other state, placed box and route. A state enclosing both ends bars only its text bands and region dividers: the label belongs inside it but must not cover its name or cross a concurrency boundary. Touching is free.

When nothing passes the strict tier, the box takes the best candidate that passes the rest, possibly over a state, band, label or route. A label overlapping a box still reads as its own transition's and a detached one does not, so collision is the right trade. The sweep prunes only against the strict tier's best; pruning by the fallback's would discard candidates the strict tier still wants. Only when neither tier finds anything does the box sit centred on that midpoint, where Tier 0 (§8.10) reports it. An inner loop's labels stack beyond its far leg, within the leader.

Rerouting one edge to make room for its label (rip-up and reroute) is not built. The fallback tier covers what it was for, except a collision that reads worse than a detour would.

### 8.8 Transitions between concurrent regions

A region is one of a state's concurrent submachines. A transition between two regions is drawn as a direct arrow. Its semantics go through the parent (exit, reset the source region, re-enter), but scav draws topology, not execution paths; the same holds for history and choice.

The arrow crosses the divider between the regions once, square to it, at one port. The divider is the line the builder draws down the middle of the gap. Decomposition splits the transition there (§8.3): the source region's frame routes to the port, the target's from it.

The slot sits on the divider at the first of three heights with room: the source region's boundary node if it faces the gap, the target's likewise, else where the source route reaches the divider. Room is a line of text from other ends on the divider and a bumper from nearby states. Each side leaves the slot on a stub square to the divider, so its first turn keeps a pad from it. Where the straight leg reaches the next state with nothing between, it is the whole route on that side. The gaps between regions are walls: routes stay out, a crossing passes only along its stubs, and no later pass moves the slot.

A direct arrow wants its regions adjacent. A region between them is crossed, `w_adjacency` prices that (§8.10), and reordering sibling regions is a search move. Edges at a fork or join are left out: adjacency is pairwise, a fan-out to three regions cannot have it in a linear packing, and pricing an unsatisfiable constraint distorts the rest. So a transition between regions can override source order.

Two cases are not handled well yet. A region whose ranks run along the divider puts the port's boundary node on a rank border, so the route detours to the region's side; we want that node on the face toward the divider. And a transition leaving a concurrent region is routed in its region's frame, where it can cross the sibling region's routes unseen. The cost compares segments across frames, so the crossing is priced; we want the frame to avoid it.

### 8.9 Transition kinds

A transition's kind is a layout and rendering input. Runtimes behave differently per kind: an `internal` transition typically neither exits nor re-enters its source, and an `external` one does both, so a drawing that shows them alike is wrong. scav does not interpret the semantics. It gives layout the one fact that follows: the kind decides whether the arrow crosses the source state's border.

| Kind | Source border | Geometry |
|---|---|---|
| `external` | crossed | An ordinary edge. A self-transition loops outside the box. |
| `internal` | not crossed | The source end sits on the border's inner face. A self-transition loops inside the box. |
| `local` | not crossed | As `internal` at the source; for a composite source it differs only at intermediate borders. |

`internal` does not imply a self-transition: a composite's transition to its own descendant can be internal.

Every transition is internal to its lowest common ancestor (the innermost state holding both ends) unless written `external`. Its route stays inside that state, through the ports of every state between. Written `external`, a transition out of a machine exits and re-enters the composite: decomposition adds an exit and an entry port, the leg between is routed in the parent's frame, and the two legs inside are routed apart (§8.6). A composite's external transition to its own child, or back, leaves and returns through one face.

When the destination encloses the source, as `Idle -> On` from inside `On`, `On`'s border is not on the route. The arrow ends on `On`'s inner face at the boundary node ordering placed, not at its centre, unless written `external`.

The model keeps the kind as written, `Default` where none is.

What follows from the rule:

- Decomposition (§8.3) does not split at the source border for `internal` and `local`, so the boundary-crossing count the cost uses (§8.10) drops by one.
- Tier 0 lets an edge occupy the interior of a state whose border it does not cross, and only that state.
- An internal or local self-transition is the outer loop mirrored inward. It is drawn in the source's loop room (space sizing reserves, §8.5), never routed, and other routes go round it. Its ends sit on a band's inner edge where its face has one, so no loop crosses a band. A pseudostate has no interior, so its loop is drawn outside. The run between the loop's ends is an occupied span (§8.6).
- How each kind is styled beyond its geometry is the builder's choice (§9).

### 8.10 Cost

The cost is the function the search (§8.11) minimises, and it is all the search knows about a drawing. Its gaps are what the search exploits: given a new lever and nothing pricing what the lever does wrong, the search spends it there. When the face a transition leaves by became searchable, the cost fell while lanes closer than a line of text increased, because nothing priced two lines a few units apart. The `crowding` term closes that gap. Reading and auditing drawings (§8.14) is how such gaps are found.

```cpp
struct Cost {             // compared lexicographically, in this order
  int32_t t0_violations;  // Tier 0: hard violations; 0 for an admissible drawing
  int64_t t1_hints;       // Tier 1: unsatisfied hints (§8.12); not built yet, always 0
  int64_t t2;             // Tier 2: the weighted sum
};
```

There are no multipliers between tiers. A dominant weight standing in for a tier inside one sum is a cost cliff that breaks local search, and it overflows.

Cost is computed from the geometry columns and the decomposition, never by re-running layout. A test can hand it two boxes and a route and check one term, and a drawing rebuilt from its columns scores what the search scored.

#### Tier 0: hard violations

Tier 0 counts defects a reader cannot recover from, and a drawing with fewer always wins. Anything priced in Tier 2 can be bought with a slightly smaller canvas; these should not be for sale. Most are impossible by construction, because the router treats state boxes, submachine boxes and placed labels as obstacles. The count catches what construction misses: a fallback, a sealed enclosure, a search move nobody anticipated.

| Term | Counts |
|---|---|
| `through_box` | a leg entering a state box other than its transition's ends and the states enclosing them (§8.9) |
| `through_band` | a leg entering a text band of a state it may cross, including the seam two bands share |
| `box_overlap` | sibling state boxes sharing area |
| `vanished` | a transition with something to draw and a route of fewer than two points or of zero length |
| `flush` | a leg running along a state's border within one `pad`, where it cannot be told from the border |
| `through_region` | a leg entering a region neither end lies in, or an external route entering both its ends' regions (§8.8) |
| `retrace` | a route turning straight back along itself |
| `self_crossing` | two non-adjacent legs of one route crossing |
| `shared_run` | two transitions' legs on one line, except a fan-in or fan-out at one pseudostate glyph; at a box every end has its own seat (§8.6) |
| `label_over_box` | a label over a state; a state enclosing both ends bars only its text bands and dividers |
| `label_over_route` | a label over any route, its own included |
| `label_far` | a label farther than the leader (§8.7) from its own route |
| `loop_unanchored` | an inner loop with an end on neither its state's border nor a ruled band's inner edge |
| `bar_side` | a fork or join bar end off its side: inbound ends share one long face, outbound ends the other, and no short end holds both |

`vanished` shows why some defects are forbidden rather than priced: every Tier 2 term scores an undrawn route as perfect, so a search that can reach one prefers it.

When the obstacles seal a route's ends apart, layout raises `rank_sep`, `node_sep` and `sub_sep` by `spacing_inflation_increment` on a copy of the caller's profile and reruns the size and route stages, up to `spacing_inflation_cap` times, keeping the least degraded attempt. The layout digest hashes the caller's profile, not the copy. A route still unreachable is drawn straight and reported with a `RouteDegraded` diagnostic, so an overlap is never silent.

#### Tier 2: the weighted sum

Tier 2 is the sum of each term times its weight. Weights are integers in `[0, 1024]`, set in the profile (§8.12).

Every term is scored in ems: counts stay counts, lengths are divided by the em and areas by its square, rounding up so a nonzero term stays nonzero. Counts, lengths and areas have degree 0, 1 and 2 in the coordinates. Scored in grid units, area was about 99% of the sum, and no weight inside the cap could bridge quantities seven orders of magnitude apart. In ems a weight reads as an exchange rate: `w_crowding` equal to `w_bends` means an em of lane at zero separation costs one bend. Normalising by `rank_sep × node_sep` was rejected because it ties the objective to spacing knobs.

Area is under 2^40 before division, so nineteen terms at weights up to 2^10 stay below 2^55, inside `int64`; the weight cap exists to keep that true. The em is at least 1, so no valid profile divides by zero.

| Term | Measures | Unit |
|---|---|---|
| `bends` | direction changes at a route's interior vertices | count |
| `crossings` | pairs of legs that properly cross, over the routed chart, each once more per border either route crosses | count |
| `corridor` | length two transitions run collinear, per pair, except the last leg two routes share into a common destination | em |
| `crowding` | per pair of parallel overlapping legs closer than an em but not collinear, `along × (em − apart) / em` | em |
| `excess_len` | per route, length past `max(end-to-end distance, its labels' summed width)`, times one plus its crossings | em |
| `length` | every route end to end, once more per border it crosses | em |
| `adjacency` | legs joining concurrent submachines that are not adjacent, fork and join excluded (§8.8) | count |
| `label` | overlapping label pairs, and labels over a band or divider of a state enclosing both ends | count |
| `label_near` | per label, `max(0, own gap + box height − nearest foreign gap)` | em |
| `area` | the box holding the drawn states, routes and labels | em² |
| `canvas` | that box widened to square, or heightened to 2:1, whichever it lacks | em² |
| `transit_bends` | bends inside a state the route only passes through | count |
| `whitespace` | per composite, its interior less its children | em² |
| `backward_starts` | start arrows against the reading direction, in quarter bends: up 1, left 4 | count |
| `leaf_aspect` | per leaf, `max(0, long − 2 × short)` beyond what its own content forced | em |
| `inside_len` | per route end inside a state the other end is not in, the route's length in each region on the way, outside the state it reaches next | em |
| `jogs` | steps under an em between two bends whose outer legs run the same way | count |
| `start_offset` | the chart's start dot, across plus down from the drawn box's top-left corner | em |
| `bar_caps` | route ends on a fork or join bar's short face | count |

Reasons behind the less obvious terms:

- `crowding` equals `corridor` at zero separation and falls to zero at one em, so nothing between "collinear" and "fine" goes unpriced. Its own weight lets a tight lane be priced apart from a shared one.
- `label_near` prices a label a reader will attach to the wrong line. A box clear of every line can still sit in the wrong channel. The margin is one line of the label's own text.
- `transit_bends`: a crossing route's bends belong in its lowest common ancestor or an end's own machine. A jog inside an unrelated state reads as part of it.
- `backward_starts`: a start dot below its state reads as the start of the flow beneath it; one to its right turns the row to read right to left, so it costs four times as much.
- `inside_len`: a route leaving its machine should leave it soon, so an end entered across a border sits near the face the route crosses. It is zero when each end on the way sits against that face.
- `jogs`: a step shorter than an em reads as a kink in a line that could run straight.
- `start_offset`: reading starts at the top-left, so the chart's start dot belongs there.
- `bar_caps`: a bar is entered and left through its long faces; an end on its short face reads as a corner.
- `leaf_aspect` prices only the growth seats add (§8.6). `whitespace` has weight 0: no weight tightened a composite without trading terms a reader sees.
- `area` has the smallest weight, because minimising it directly gives crammed drawings with snaking edges.
- `canvas` is the box a reader views the drawing in. A drawing taller than wide, or wider than 2:1, leaves the rest of a screen empty, so that space is priced as area too. Within that range it equals `area`, so both weigh space a reader sees.
- `excess_len` pulls against area: a compact drawing forces detours, so pricing detours rewards sprawl.

`label` and `label_near` are zero without space requests, since nothing is placed (§8.14). Ordering's crossing count, inversions within one rank gap of one frame (one submachine's drawing area), is not interchangeable with Tier 2's count over the routed chart; a decision taken on the first should be checked against the second.

#### Weights

The weights are set by hand as exchange rates and are not fitted yet. A crossing weighs what a bend does, and a label overlap more than either. `tools/fit.py` is the intended instrument. It fits the defects a reader counts in the drawing the cost picks, not pairwise ranking agreement, because a cost can order most pairs correctly and still put the wrong drawing first. It does not know every term yet, and the corpus needs to grow before a fit can generalise. `cost_shares` reports each term's share of Tier 2 per chart. Changing a weight, the font or the packer changes the output: the profile version moves, and so do the goldens.

#### Scoring fast

The search scores every candidate, so scoring must be cheap. Tier 0 descends the state hierarchy from the root, skipping a subtree once a leg's bounding box misses a child's box; this is exact because every child box lies inside its parent's. Scoring per frame was rejected because legs leave their frame's rect and enter grandchildren and sibling regions. Every sum is independent of order, so the cost is deterministic (§12).

### 8.11 Search

Ordering, sizing and routing (§8.4–§8.6) each decide by rule and produce one drawing. The search treats that pipeline as a candidate generator. It overrides those decisions one at a time, lays out each variant whole, and keeps whichever one the exact cost (§8.10) prefers.

scav aims for a search that uses every core and returns a near-optimal drawing in a time that keeps the edit loop interactive (§8.2). Deeper search finds cheaper drawings, but over the corpus readers ranked them no better (Schedules, below). Depth also exposes what the objective fails to price, and the fix for that is a cost term (§8.10). The search is for real trade-offs. The stages build in what is plainly right, such as a straight line between facing states.

#### What the search varies

A drawing is a function of the profile, a row and a set of pins. A **row** is one entry in a fixed table of whole-chart sizing knobs. A **pin** records one choice that overrides a stage's rule. Pins are inputs to the stages, not patches to their output. A move adds a pin and re-runs the stages, and undoing a move means laying out with the earlier pins, so the search needs no rollback state. Pins name states, transitions and legs (a leg is one segment of a transition's split run), never internal node indices.

| pin | decides | rule without it | searched by |
|---|---|---|---|
| rank `--rank S:R` | a state's rank in its frame | longest path | Level 1 |
| cut `--cut T:L` | whether a multi-rank segment is chained through bend nodes | always | Level 1 |
| reverse `--reverse T:L` | which edge of a cycle is turned round | depth-first walk in declaration order | Level 1, kicks |
| end `--end T:L:E:F` | a route's face at a box, or a port's side | separation rule; facing pass | Level 1 |
| loop `--loop S:F:E` | where a self-loop's room sits | §8.5 | Level 1 |
| fold `--fold F:M[:L]` | whether a frame's rank run folds, and where | scale measure | kicks, refold pass |
| orient `--orient F` | whether a frame's ranks run down the page | across | kicks |
| grow `--grow S:W:H` | how many seats a state's faces hold | contents and kind minimum | kicks |

The row table has 16 rows, built from four bits over the profile. Bit 0 flips the box packer, bit 1 turns on compaction, bit 2 sizes frames against the owner's hole instead of the profile's aspect ratio, and bit 3 always folds. Row 0 is the profile as given.

In-rank order is not searched. Decomposition leaves each frame's graph small, so the crossing sweeps already reach a local optimum under adjacent swaps, almost always with zero crossings. Cross-axis coordinates and the path of each route are not searched either. Those belong to Brandes–Köpf and to routing's own grid search.

#### Levels

**Level 2** lays out every row the schedule admits, sizing and routing each one in full, in parallel. Every row is scored under the caller's profile, so all rows compare on one scale. Row 0's diagnostics become the run's, and an unviable row 0 fails the run. Some rows differ only in knobs no sizing of the chart reads. Those rows reduce to one canonical row and are searched once.

**Level 1** runs a steepest descent from each viable row. The **incumbent** is the best drawing so far. A round lays out every move, meaning the incumbent's pins plus one more, and scores each move exactly. It takes the best strict improvement, with ties going to enumeration order. Rounds repeat until no move improves. Two kinds of candidate are never taken: one that fits only after the spacing-inflation retry widened the whole chart, and one with a route degraded to a straight line. The first is a bigger drawing rather than a better placement, and its pins would not reproduce it. `portfolio_k` caps the moves of each kind that one search offers. Each kind has its own counter, because on a shared budget the first kind used up the candidates the next kind needed.

Rows are ranked by the cost they end at, not the cost they start at. On one corpus chart, a row that started 19% cheaper finished 51% dearer.

**Kicks** handle structural choices. These reshape ranks, chaining and routes at once, and their first effect is often worse, so a strictly improving descent never takes them. On `estop`, reversing a different edge of a three-state cycle scores 3,218 against an incumbent of 3,073. Searching on from there reaches 990, with one bend in the whole drawing. Taken greedily, the first such change to improve can also lead to a dearer basin. A kick is iterated local search: apply the change, search to convergence, and keep the result only if it beats the incumbent. There are four kinds:
- reverse a cyclic edge;
- turn a frame's ranks to run down the page;
- flip a frame's fold;
- grow a leaf state whose route ends outnumber its seats, by one to four times its seats per pair of faces, so size and faces are decided together.

A kick drops the rank, cut, end, fold and loop pins of its frame. It searches that frame, then the enclosing frames, then that frame again, until nothing improves. The surrounding frames had converged on the old extent and port sides, which is why the search moves outward. A round tries every kick in parallel and combines each frame's best improving kick. The combination is taken if it beats the best single kick. Otherwise the best single kick is taken, and each other frame's best is stacked on it where it still improves. Rounds repeat until no kick improves. One whole-chart search then settles the result. A row whose converged drawing repeats an earlier row's is not kicked.

Under a candidate list (Schedules, below), each row is searched twice from its Level 2 drawing: once with the list and once without, each through its own kicks. The row keeps the cheaper result, ties to the listed search. A list makes where a search ends depend on its exact path, so without the second search a small layout change moved which charts drew well.

The **refold pass** is a second Level 1 search from each row's pins, with moves that shift where a folded frame cuts. Each row keeps the cheaper of its two results. The layout's result is the cheapest row, ties to the lower index.

#### The runner-up on a kick's first round

Two nearly tied moves can lead to different basins, and a descent commits to one. In a row's first kick round, each kick's descent notes a runner-up among its first two moves taken. The runner-up is an improving move that differs from the move taken and comes within a sixteenth of its Tier 2. If the kick's search ends no cheaper than the incumbent, a second search runs from the runner-up, and the cheaper result stands. This is a beam of two on one round. It costs extra searches. Later rounds start from what the first round took, so on some charts a cheaper first round ends dearer.

#### Schedules

A schedule is a named set of the profile's search fields (§8.12). Callers choose one with `--search NAME` or `scav_profile_search`.

| schedule | rows | Level 1 | kicks | refold |
|---|---|---|---|---|
| `culled` | 8; no compaction rows | every move, less don't-look skips | the 4 cheapest rows | rows repeating no other |
| `full` | 16 | every move | every row | every row |
| `fast` (shipped default) | row 0 | each round's most charged tenth, at least 16; then again without the list, the cheaper kept | ≤ 8 rounds of the 16 most charged, each confined to its frame | none |
| `--no-search` | the schedule's | none | none | none |

**Don't-look bits** (culled and fast). A move is skipped while its last score could not beat its round's incumbent and nothing it reads has changed. A round that takes nothing after skipping moves is followed by a round of just those moves, so a search still stops only at a local optimum of its last enumerated round. The bit is set from the route-only bound, so the offered moves are the same at every thread count.

**Candidate lists** (fast). A move's charge is the Tier 2 its subject carries in the incumbent. For an end move, a cut or a reversal, the subject is its transition. For a rank or loop move, it is the transitions ending at its state or a descendant. For a fold, it is its frame's segments. Unlisted moves wait for a later round, as don't-look skips do. Each row is also searched without lists (Levels, above).

`fast` is the default. Over the 14 hand-written charts it takes about a fifth of `culled`'s wall and CPU time, and draws 6 of them dearer by Tier 2 and 4 cheaper. In a blind comparison over the corpus, readers ranked the two alike: a mean rank of 1.29 each, and each first on 10 of the 14 charts. A second comparison, over the 11 charts where they differ, ranked `fast` 1.64 and `culled` 1.82. On bottler, kiln and tcp, where `culled`'s drawing costs much less, `culled` drew clearly better (§15). `full` is the reference the culled schedule is checked against.

The search is chaotic: a different pick between near-equal moves leads elsewhere. A nonzero `jitter_seed` adds a hash of the seed, under 2‰ of Tier 2, to how a round ranks its improving moves and kicks. A move is still taken only on a strict improvement in true cost. Runs under a few seeds measure the noise that search changes are judged against (§8.14).

#### What a result rests on

A result reproduces from its row and pins. `scav dump --layout` prints them after `rests on` as `--portfolio-row R` and the pin flags above. It leads with `--profile`, `--search`, `--jitter-seed` and `--no-text` where the run used them, and ends with `--no-reclaim` where it did. The same flags with `--no-search` lay the drawing out again byte for byte. The printed pins are the ones the facing pass (§8.4) starts from, so a replay turns the same ports. `layout_run` takes pins as input and returns them. With the run's row and a zero budget it reproduces the run, and with a budget it searches on from those pins.

Replay has three uses:
- **Counterfactuals.** Edit the pins toward the drawing a reader wants, then score it. A cheaper result means the search lacks a move. A dearer one means the objective is wrong.
- **Traces.** A trace re-derives the winning drawing from its pins, so it records why the shipped drawing came out as it did (§8.13).
- **Tests.** Corpus tests replay committed pins with the search off, and a few cases check that the search still reaches those pins (§13.3).

#### Memos

Each memo is keyed on everything its step reads, so a hit returns what the step would compute. The frame memos are per thread, and the rest are shared across a layout's threads.
- **Frames.** Each frame's ordering, sizing and coordinate assignment. A candidate usually differs from the incumbent in one frame.
- **Scores, by drawing.** The key is sized geometry, faces, per-segment ports and bends, and the profile less sizing-only knobs. The row is not in the key, so a drawing reached from another row or other pins takes the stored score. A second index from row, laid ordering and faces skips sizing as well.
- **Whole searches.** The key is objective, row, budget, start pins, scope and beam. Kicks, combinations and settling passes often start where another search did.
- **Labels.** Keyed on each box's local placement problem.

The score memo compares keys whole. The frame and search memos compare a 64-bit hash plus an independent 64-bit fingerprint. Every memo is bounded and empties when full, which loses hits, never correctness. A traced run bypasses the memos.

#### What keeps it cheap

An exact cut must draw byte-identical results whether it is on or off. Each one has a test mode that lays out every skipped candidate whole and compares (§13.3). A cut that changes what the search finds is a schedule choice.

- **Parallelism.** Rows, moves, kicks and the rows' kick loops all run on the process's one pool. Each candidate's stages run on one thread. Results reduce in enumeration order, so the thread count never reaches the output (§12). A round keeps a cost per candidate, not a layout. It re-lays only its winner, reusing the routes of frames the move left alone or only shifted.
- **Moves not offered.** These are a rank move to the rank its state's last pin names, a loop move that leaves the room in place, and a face at a box end the router would seat the same way. Faces are also not offered at ends whose route neither bends nor pays a charged term while Tier 0 is zero, except a start arrow's arrival at its frame's leading cross face, which seats the dot across (§8.5) and so is scored through ordering and sizing. A drawing another thread is routing waits for the memo's answer.
- **Bounds.** After sizing, a lower bound on Tier 2 counts what any routing must pay. That is area, canvas, whitespace and adjacency as sized, plus, per transition, the L1 distance between its end boxes and the fewest turns from seat to seat. Area, canvas, the start dot's offset and the distances first take off every lane room the reclaim could close (§8.6), and whitespace counts only where there is none. Each term holds because weights are non-negative, routing only grows the drawn box, and an axis-aligned path is at least the L1 distance. A move whose bound cannot beat the incumbent is not routed. Routing stops frame by frame, and scoring stops term by term, once the count reaches the incumbent. A labelled round routes first and places labels only where the bound can still win.
- **Lean candidates.** A candidate makes almost no heap allocations in steady state, keeps its scratch per thread, and uses compact records.

A chart's size does not shrink its search. Budgets are counts per kind, never a clock or a function of size. The answer to an expensive candidate is a cheaper candidate.

#### Directions

- Re-deriving only the frames a move touched in ordering and sizing, as routing already does. Sizing needs two snapshots per frame, since an owner grows its children after packing.
- A bound taken as a delta from the incumbent.
- Moves proposed against the defects Cost attributes, beyond fast's candidate lists.
- A wider search: several incumbents, kicks before a row converges, every row kicked, restarts or uphill moves.
- A kick that copies one instance's converged pins onto a sibling instance of the same document.
- A lower bound that prunes whole rows and kicks.
- Force-directed relaxation as a candidate generator.

### 8.12 Profile and hints

#### Profile

A profile holds every number layout reads, as a flat block of 32-bit integers. `profile_id` and `profile_version` name it, and the whole block is hashed into the layout's inputs digest (§12). A change to the field list, or to a shipped value that moves geometry, is a new version.

| Group | Fields |
|---|---|
| geometry | `pad`, the ring inside a box's border |
| separation | `rank_sep` between adjacent ranks, `node_sep` between neighbours in a rank, `sub_sep` between packed sibling submachines |
| type | `font_size_grid`, also the em that Tier 2 lengths and area are scored in (§8.10); line height as a ratio |
| pseudostates | minimum width and height per state kind |
| packing | the desired aspect ratio `dar_num`/`dar_den`, `trybox`, `sm_tiebreak` (§8.5) |
| cost | the sixteen Tier 2 weights (§8.10) |
| search | budget and schedule fields, `sweep_count` and `jitter_seed` (§8.11) |
| retry | how many times, and by how much, layout widens every separation when a route finds no way through (§8.6) |

Loading a profile rejects any field out of its range rather than clamping it. The ranges bound the arithmetic: the weight ceilings bound the Tier 2 sum, and the aspect-ratio bounds keep `total_area * dar_num` below 2^50 before its integer square root.

Two profiles ship as data: `readable`, the default, and `compact`. Both carry the `fast` search schedule (§8.11), and another schedule sets the search fields on either. The CLI takes them as `--profile` and `--search`.

There is no print profile. Fitting a page would need top-down sizing, which §8.5 rejects.

#### Hints

Hints are how an author steers layout. Authored hints aren't built yet. The search's pins (§8.11) can be passed on the CLI today and cover some of the same ground, but they aren't part of the document.

We want hints to be columns, like geometry: core would resolve `scav:` attributes at load into integer columns, so layout never sees a string or a path. An authored hint, such as `scav:right-of` or a `scav:pin` fixing a state's position, is an authored column and round-trips through its attribute; a hint an app computes is derived and overwritten (§5.1).

Source order is the main hint and costs no syntax. Packing preserves order, so model order becomes reading order; that is why the printer never reorders structure (§6). The cost of transitions between concurrent regions may still override it (§8.8).

Known needs are relative position across a containment boundary and the stacking direction of sibling submachines. Hints sit inline next to their subject, and earlier hints win. An over-constrained set drops the lowest-priority hint with a diagnostic rather than failing. Hints rank below forbidden outcomes (Tier 0, §8.10) and above priced ones (Tier 2). Relative hints travel with an included document; absolute pins don't, since a pin is authored in its own document's frame.

### 8.13 Trace

Geometry columns say where a route's vertices ended up, not which stage put them there. A trace records the decisions. When a drawing can't be explained from its trace, the trace is missing an event, and the fix is to add one rather than a throwaway print.

A trace is a stream of fixed-size events, each a kind tag and a payload. It is for developers: not in the geometry ABI, not hashed, not saved with a chart. Events name entities by `StateId`, `TransId` and `SubmachineId`, never by node index, which depends on how a frame was built. They record the decisions that shape a route (ranks, reversals, chaining, placement, ports, seats, lanes, folds, degraded routes, scored candidates) and the search's rows and kicks. The event set is internal, so adding one changes no ABI.

A traced run is single-threaded and skips the memos. On one thread, event order depends only on the algorithm, so two traces can be diffed; a memo hit would emit nothing.

`scav dump --layout --trace` runs the search normally, then lays out the winning row and pins again with the trace attached and no search budget. This traces the drawing that ships, not the candidates the search discarded. `--trace-search` traces the whole search instead, and `--trace-outline` records only each row's searches and each kick's score and take, which stays small on large charts.

This works because a drawing is a function of its row and pins, which `scav dump --layout` prints as its `rests on` flags (§8.11). Every corpus and gauntlet chart hashes the same traced as untraced; without that, a trace would describe some other drawing.

A traced run streams. Each event is encoded as it is emitted, a kind byte and varint fields, into fixed-size chunks handed to the caller, so memory stays bounded. With `--trace-file` the CLI writes the binary stream to a file whose header names each event kind and its fields, and `scav trace FILE` prints it as JSON, refusing a truncated file or one another build wrote.

The public surface is `layout_trace`, which runs layout with a trace attached, and `TraceDecoder`, which turns chunks into JSON. Tests assert on decoded typed events, not on text. `tools/trace.py` summarises a trace per transition or prints a search outline.

### 8.14 Measuring quality

The likeliest failure is drawings that score well on the cost (§8.10) and that readers find worse than PlantUML's. No cost vector detects that, so quality is judged on the page.

**Side by side.** `tools/baseline.py` renders each chart with scav, PlantUML and elkjs, and `tools/poster.py` puts them on one page. PlantUML runs with its built-in Smetana engine so the result doesn't depend on a host Graphviz, and `--puml` renders real `.puml` sources where names match. We look at the page after every layout or search change.

**Tier 0 first.** Neither incumbent draws an edge through a box, so a Tier 0 violation (§8.10) would decide a comparison by itself. scav must draw a chart with none before comparing it.

**Blind comparison (not done yet).** We want readers to rank the same chart drawn by scav, PlantUML and ELK without knowing which is which, over the transcribed corpus. The bar is that readers clearly prefer scav's drawings; if they don't, the rest of the toolkit is not worth building (§1). Each engine's styling identifies it, so hiding names hides nothing; the panels need one visual style. Canvas area and aspect are compared too: we want a drawing no larger than its content needs, at an aspect a page can take without rotation.

**Defect counts.** `tools/audit.py` counts reader-visible defects per class in a rendered SVG, such as a label over a box or another route, overprinted text, or routes sharing a run. `tools/review.py` marks each finding on its drawing, since several classes rest on a chosen threshold. `tools/candidates.py` audits every row of the search table and reports, per class, the fewest defects any row reaches and how far the pick is from that, which says whether a defect belongs to the weights, the search, or a stage.

**Sorting a defect.** A defect on the page is one of four things, and which one decides the fix:
- a construction rule: something trivially right, like a straight line where one fits or a start state beside the state it enters, that the stages should do unasked rather than leave to the search;
- a search dimension the search lacks;
- a cost term that prices the wrong thing;
- a stage bug.

To tell them apart, take the `rests on` flags (§8.13), edit a copy to draw what the reader wants, and score it. Cheaper than what shipped means the search lacks a move; dearer means the cost is wrong.

**Isolated charts.** Every layout rule gets a test on a chart small enough to name every route, before its effect on the corpus is read. A defect found on the page becomes a one-element chart in the gauntlet, the suite of such charts (§13.3).

**Two scales.** Tests and goldens lay out with no space requests; renders use measured text. Numbers from one are never compared with the other.

**Noise.** Corpus cost deltas are tripwires, not evidence of quality: changing only the order in which moves are tried shifts a chart's cost by −4% to +18%. A change to the search is measured over several jitter seeds (`tools/jitter.py`), and it is worse on a chart only when every one of its runs is more than 2% above every run of the other.

### 8.15 Tried and set aside

- **Incremental layout and its machinery** (a stability cost term, a prior layout as input, hysteresis, sticky packer choices, dirty-region tracking, quick and polish modes): stability across edits is not a goal (§8.2).
- **Topology-shape-metrics**: needs a planar graph. Statecharts are not planar, planarization is NP-hard and practical to a few hundred vertices, and nesting rests on c-planarity.
- **VPSC**: coordinates are generated, not adjusted, so longest-path separation is exact and integral. VPSC adds only minimum displacement from a prior layout, and there is none.
- **General LP for nudging**: floating-point simplex under degeneracy isn't deterministic across toolchains. Routing degrades deterministically instead (§8.6). Integer network simplex over difference constraints avoids this and is still open (§15).
- **Active bundling** (pulling routes onto a shared trunk): a detour to merge costs length on every reading, and a term that rewards touching routes lets the optimiser draw one edge on another.
- **PRISM, GTREE, FORBID**: iterative floating-point solvers, which don't fit integer, deterministic layout (§12).
- **EditLens randomized nudging**: leaves residual overlaps and is randomized.
- **Frame turns, folds and growths as greedy moves**: the first improving one led to a worse basin, so they are kicks (§8.11).
- **A frame-mirror move**: it cost 15% more evaluations and led one chart to a much larger drawing.
- **Uphill moves on a temperature schedule**: no measurement sets the schedule, so structural choices are kicks instead (§8.11).
- **Skipping a move that scored invalid before**: it is usually invalid again, but skipping it left several charts dearer.
- **Discarding moves worse on area and crossings before routing**: the cost stop already ends the ones that can't win, so the rest it discards are winners.
- **A lower bound inside a row's search**: it pruned nothing, because a local search's neighbours are near-ties.
- **A `fast` that searched the cheapest-starting of eight rows and scored every rank move**: it held the straight runs and one-turn exits of §14.3 item 2 by search, at 1.6× `fast`'s CPU. A blind comparison ranked it last of three, 2.18 against `fast`'s 1.64 and `culled`'s 1.82, so those properties wait on construction instead.
- **Search shortcuts**: capping a kick's depth, keeping a kicked frame's pins, screening kicks by their starting cost, skipping stale kicks, folding the facing flips into the pins, dropping duplicate rows at the start, and a budget per round. Each was measured and lost.

## 9. Drawing: DrawList, reference builder, SVG backend

The `DrawList` is the drawing contract. A builder turns model columns into one; a backend turns one into SVG, ImGui calls, Canvas or anything else. Either side can be the app's.

```cpp
struct Prim {
  PrimKind kind;        // rect, rrect, line, polyline, path, text, circle, arc, image
  int32_t  depth;       // draw order
  uint32_t style, clip; // -> style table, clip-rect table
  ElemRef  origin;      // the entity drawn, or none (§5.2)
  Span     points;      // absolute grid units; count fixed per kind
  StrRef   payload;     // text, or an image id
  int32_t  a, b;        // radius, or arc angles in 1/64 degree
};
```

- Draw order is an explicit `depth`, not array position, so lists append: an app adds the reference builder's output to its own and depth decides interleaving. scav reserves no depth ranges.
- A clip is a per-primitive index, not push and pop, because a scope pair can't survive a sort by depth.
- Identity is `origin`. The SVG backend derives `class="scav-state scav-id-12"` from it; a class string in the IR would leak SVG into every backend.
- Styles are a separate table, so recolouring rewrites only `styles` (§10).
- Images are raster, registered by the app with their dimensions, so no backend needs a decoder to size one.

The application owns the builder and the render loop. A builder that also draws threat radii or links distant states needs no scav change, since it has the whole model and every coordinate.

The reference builder draws PlantUML-style states: the name centred in a header band, then a rule and the description. The measuring pass and the emitter use one helper, so the header is a band and a wall (§7.1).

A `DrawList` has a canonical form, sorted by depth and content with deduplicated tables, so two builders that draw the same picture in different orders compare equal. It is a better test surface than SVG text.

No backend adds an extent limit; where an output format has one, exceeding it is a diagnostic, never a silent rescale.

The SVG backend writes integer grid units under one integer `viewBox` and never prints a float, because float-to-decimal output differs across C libraries. To keep text matching scav's metrics, it sets `textLength` from scav's advance sums, disables kerning, and can embed the bundled font. Text is never converted to paths. `arc` is refused rather than approximated until a builder needs it, since converting angles to endpoints needs trigonometry scav doesn't have. PDF is out; convert from SVG.

## 10. Live highlighting

scav aims to let a debugger render a running statechart and highlight its states, machines and transitions in real time as it executes. The layout stays still; only the appearance changes.

This needs almost nothing from scav. Geometry is in columns and doesn't change while the chart runs, so each frame the app rebuilds its `DrawList`, or keeps it and rewrites only `styles` (§9). When the chart itself is edited, it is laid out again from scratch (§8.2), and that speed keeps the edit-run loop interactive.

Two rules are scav's:

- Appearance must not change metrics. Recolour freely, but a change of font, weight, size or text resizes boxes and forces re-layout. If active states are bold, measure them bold always.
- Geometry carries a generation counter, `scav.geom.gen`, bumped on every layout, so a builder can tell it is reading a model mid-update.

scav models no time or activity and defines no event vocabulary. The app computes the active configuration and folds recent events from its target into the colours it passes its builder, decoding with its own plugin. Appearance is immediate-mode, a pure function of `(events, now)`, so a recorded log with a fixed `now` reproduces a frame exactly.

The interactive viewer and its ImGui backend are not built yet; the pipeline today ends in SVG.

## 11. C ABI, bindings, and the browser

The C ABI is flat `extern "C"`: opaque handles, plain structs, out-parameters, integer error codes and `scav_abi_version()`. Each library has its own C header.

- Five handles: chart, loader, metrics, images and drawlist. Metrics is immutable and shared across threads; the others are single-threaded per instance. There is no global state and no init call.
- Only handles and fixed-layout structs cross, with no padding; variable data is `{off, len}` spans into arrays exposed separately. Strings are spans, not `char*`.
- Every caller-allocated struct crosses with its `sizeof`, so a binding built against another header gets `SCAV_E_ABI` before anything is read, rather than layout reading past the struct.
- Output arrays use one protocol: ask for the count, then pass a buffer. A short buffer is an error, never a truncation.
- Nothing is a callback. Routers are chosen by name, because a function pointer would run binding code on worker threads under `-fno-exceptions`.
- Geometry comes back as columns, read by name.

The ABI description is extracted from the headers by a scraper, with a probe compiled by the shipping compiler measuring every struct, and committed as JSON. A test asserts it matches, so an ABI break shows up as a diff in review. Bindings are generated from it, plus a thin idiomatic layer; Python works this way today. The distribution unit is one shared library, `libscav`, with the bundled font's metrics compiled in.

What's missing is the model (§5.1): a Python app can draw scav's way but can't read an entity row, so it can't write its own builder. The plan is to expose entity arrays as read-only columns under reserved names (`scav.model.state`, …) and project the existing C++ builder, validation, column registration and path resolution one function each. They should land together, because a binding that can read but not write is a viewer.

Parsing takes bytes, and fetching them is the app's job. The loader resolves includes without callbacks: add the root, read the pending list, fetch and add each, repeat, finish. The app owns fetch policy, caching and parallelism. A document's id comes from the include graph, not arrival order, so a parallel fetch gives an identical model (§12). Document names are byte-wise keys, with no `realpath` or case folding, because those answer differently on a disk, in a zip and over HTTP.

A browser build needs single-threaded determinism, byte inputs everywhere, and the font as bytes, all of which hold today. The wasm build itself is not set up yet (§4.4). A web app would run core, layout and draw in wasm and render the `DrawList` in JavaScript, which beats an ImGui canvas for text selection, accessibility and zoom. The wasm build would also export the C++ SVG backend, so static SVG comes from code CI tests.

## 12. Determinism

Layout output depends only on its inputs and is byte-identical on every conforming C++20 toolchain. The code relies on nothing an implementation may choose, so the guarantee belongs to the C++ abstract machine, not to the compilers CI runs (§13.3). Users bring their own compilers.

Work is cut into shards, contiguous index ranges whose count comes from the model alone, `clamp(bit_ceil(ceil_div(entities, 64)), 1, 256)`, never from the core count. A shard writes only its own slots, and a serial pass merges them in index order. One process-wide pool runs every shard: the first free thread takes the next one, and nested calls share the pool rather than splitting a thread budget. Which thread ran a shard changes wall-clock time and nothing else.

`scav selftest` checks the guarantee on the user's toolchain. It lays out the embedded corpus on one thread and on the pool, and compares three hashes per chart with goldens compiled into the binary. A mismatch with the golden is a toolchain finding; a mismatch between one thread and the pool is a sharding bug. The inputs digest covers the profile, the router and the space requests. The structural hash covers each route's shape as direction tokens, plus port sides and border depths, seeded with the model's structural digest so that two models that lay out alike still hash differently. The coordinate hash covers positions, so a pure translation is its own reviewable diff. The inputs digest does not seed the other two, because space requests move whenever a label's width does.

Rules:

- Layout and text metrics use integers only.
- Randomness is stateless and position-addressed: `rnd(seed, stage, item, step)` through the splitmix64 finalizer.
- Synthesized ids derive from a stable global key, never from shard ranges.
- Reductions combine in index order with an associative operator. `argmin(value, index)` qualifies; saturating add does not.
- Comparators are total orders ending in a stable key from the input. A sort that reaches output uses scav's own stable merge sort.
- Hashes that reach output use scav's own xxHash32.
- Rectangles are half-open.
- Every loop has a fixed cap. A retry loop that gives up emits a diagnostic; a search sweep reports counts.
- Text is normalized at parse to LF, no BOM, NFC, so line-ending conversion or decomposed Unicode cannot change names, and with them metrics and coordinates.

Banned, each for a known divergence: `int`, `long`, `short`, `unsigned` and plain `char`; `size_t` in arithmetic (32 bits on wasm32); `std::hash` and pointer-keyed containers; iterating an unordered container where order reaches output; `<random>` and `<cmath>`; raw `/` and `%` on values that may be negative (use `floor_div`, `floor_mod`); bitfields, enums without an underlying type, and hashing a struct's bytes; compiler builtins and `__int128`; locales and directory iteration order; side effects in function arguments; out-of-range shifts.

Signed overflow is undefined, so layout's coordinate budget rules it out (§8.3) and UBSan checks; `-fwrapv` has no MSVC equivalent. Exception, RTTI and optimization flags never change output. `libscavlayout` includes only `<cstdint>`, `<cstddef>`, `<bit>`, `<limits>`, `<vector>`, `<array>`, `<utility>`, `<type_traits>`, `<cstring>`, `<atomic>`, and `<algorithm>` for predicate queries, with `std::sort` and every other order-deciding algorithm banned by name. A CI check enforces this, so bringing your own compiler never means bringing your own sort.

## 13. Engineering

### 13.1 Language and data-structure rules

C++20, as plain data and free functions:

- Data is plain aggregates with no inheritance, methods or virtuals. Ids are strong types: `struct StateId { uint32_t v; };`.
- Records link by ordinal, never by pointer, and are compact: the smallest fixed-width type per field, no padding.
- Errors are return codes and out-parameters.
- Containers are `std::array`, `std::vector`, and `PodVector`, whose element types share one out-of-line growth path.
- Not used: exceptions, RTTI, modules, coroutines, `<regex>`, and `std::thread`, whose only failure channel is an exception.
- `std::format` takes literal format strings only. Libraries never touch `cout`, `cerr` or `cin`; they report by returning data.
- Runtime polymorphism has one site, the internal router interface (§8.6).
- Discouraged unless a comment says why: `<ranges>`, clever `<algorithm>` chains, stateful classes, work in constructors, SFINAE, CRTP, type-level computation, and `auto` that hides a type.

Prefer templates that take a functor, so a comparator inlines instead of costing an indirect call per element as with `qsort`; `const` locals, initialized by an immediately invoked lambda when they need computing; and explicit loops with early returns. A reader should be able to follow control flow from the source.

Data belongs in the columnar model (§5.1) if it outlives the call, is serialized, is hashed into output, or is addressed by path. Anything else is scratch and may use whatever is convenient, such as hash maps, priority queues and union-find, as long as no iteration order or hash value reaches output. `HashMap` has no iterators, so iterating one does not compile. What this rules out is a graph of long-lived heap nodes, which cannot be serialized, hashed or tested.

### 13.2 Build

CMake and Ninja. scav is a library meant to be consumed, and CMake has `install()`, exported packages and `find_package`, which GN lacks. Any conforming C++20 toolchain builds scav, and the exported targets carry no compiler-specific flags.

For developers and CI, envy provisions cmake, ninja, python and doctest, plus clang-format and clang-tidy. CI's Linux compilers come from a container image rebuilt weekly, so a new compiler release is tested on the next push. `build.sh` or `build.bat` takes a clean checkout to green tests. Everything generated, the envy cache included, lives under the gitignored `out/`, so `rm -rf out` is a factory reset.

Each library builds twice, shipping and testable. Release builds layout's hot stages at `-O3` and the rest at `-Oz`, and strips unreferenced code. Third-party code is permissive and not copied into the tree: doctest, and for the planned viewer ImGui, stb_image, Lua and sol2.

### 13.3 Testing

All code is tested; work is done when its tests are. Testability comes from pure functions, not mocks or interface seams, which hide control flow. A file-local function sits between `SCAV_INTERNAL_BEGIN` and `SCAV_INTERNAL_END`, which give it external linkage in the testable build so a test can declare and call it.

A unit test reads no file and runs no parser or earlier stage. It builds its inputs in memory, so a rank-assignment bug fails one test that types in a graph, not a golden three stages later. That is why every stage's intermediate type is in a header.

A corpus chart with sixty transitions says whether a diagram is good, not which transition went wrong. So scav also keeps a gauntlet: one layout element per chart, held to properties a reader would check rather than to a hash. Each defect found on the corpus becomes a gauntlet chart with the assertion that would have caught it. A property that does not hold yet is carved out with its count pinned. The gauntlet checks what the shipped search draws.

Other classes: functional, over the corpus of synthetic and hand-transcribed real charts; golden, layered by stage so the first stage that moved says where review starts; property (round-trip, no box overlap, no edge through a box); determinism (§12); sanitizers; fuzzing of the parser and loader; Python bindings; baseline comparison (§8.14); performance floors on generated inputs, to catch accidental quadratic behavior; and a regression test for every fixed bug. Branch coverage is measured, and a source file with no tests fails the build.

CI builds debug, release and testable on macOS clang/libc++, Linux clang/libc++, Linux clang/libstdc++, Linux gcc/libstdc++, Windows MSVC and Windows clang: three standard libraries and three compiler vendors. A `wasm32-wasi` row is planned. The testable build must match release byte for byte. Tests are tiered by cost: a fast tier on every build in seconds, a full tier under five minutes in CI, and the heaviest searches opt-in. Thread tests include odd counts, which expose reduction bugs that powers of two hide.

### 13.4 Repository layout

```
include/scav/            cross-library vocabulary: plain types, no functions
src/scav_*.h             private primitives: sort, hash, integer math, randomness, threads
src/<lib>/               core (lang/, model/, load/), layout, draw, svg; tests/ holds suites
src/<lib>/include/scav/  the library's public headers
apps/cli/                the scav executable
abi/  bindings/python/   the ABI description (§11) and generated bindings
test_data/               corpus charts, gauntlet charts, goldens
functional_tests/        Python tests driving the CLI and the C ABI
assets/  cmake/  tools/  docs/
out/                     gitignored build output and envy cache
```

Unit tests sit beside their sources. Each library's public API is one C++ header, `scav/scav_<lib>.h`, plus one C header, and that directory is its only public include path, so a consumer cannot name a private header. With one header per library a reader never hunts for a symbol, and each function carries its section's prefix (`parse_`, `lex_`, `diag_`).

## 14. Where things stand

The code is the record of what exists. This section is a short map of it, by area, with a pointer to the section that describes each part.

### 14.1 Works today

- **Model** (§5): the columnar chart, with ids as ordinals and tombstones, a source span on every row, extension columns registered from C++, an append-only C++ builder, and structural validation. Multi-document networks load through an iterative loader that resolves includes, aliases and paths the same way on every transport.
- **Format** (§6): the `.scav` parser, with NFC normalization and a nesting-depth limit, and the comment-preserving canonical printer.
- **Layout** (§8): ranking, ordering, Brandes–Köpf coordinates, bottom-up sizing with rectangle packing, and orthogonal routing with nudging and a seat of its own for every end. Label placement, decorated states, transitions across a region divider, and state growth. Cost (§8.10) and search (§8.11) choose among whole-chart candidates and pinned alternatives. The default search is `fast`: in a blind comparison readers ranked its drawings with the deeper `culled` schedule's, and it takes about a fifth of the time. Two profiles, `readable` and `compact` (§8.12), and a decision trace (§8.13). Output is identical at every thread count (§12).
- **Drawing** (§9): `DrawList`, the font metrics helper with its bundled font, the reference builder, and the SVG backend.
- **Highlighting** (§10): only the groundwork. Every draw primitive names the element it came from, and SVG output gives each element its own class.
- **ABI and bindings** (§11): five handles; the loader, a read-only column accessor, layout, text measurement, `DrawList` and SVG from C; the ABI JSON, extracted and checked against a golden; and a Python binding generated from it over the shared library.
- **Platforms** (§4.4): static and shared libraries and an installable CMake package on six native targets: Linux with clang on libc++ and libstdc++ and with gcc, macOS with clang, and Windows with MSVC and with clang. CI runs ASan, UBSan and TSan, and MSan on Linux.
- **Tools** (§4.3, §8.14): the CLI's `fmt`, `check`, `deps`, `dump`, `trace`, `render` and `selftest`. Python scripts render scav beside PlantUML and elkjs, count reader-visible defects, mark each one on its drawing, compare two searches side by side, and fit cost weights.

### 14.2 Not built yet

- **Model**: in-place editing with undo and redo; a bulk attribute path.
- **Format**: layout hints as `scav:` attributes (§8.12); a strict mode that rejects unknown attributes.
- **Layout**: port order along a border; compaction along the layering axis, with each rank gap sized to what it holds; label rules (above a horizontal line, near its own line, outside a parallel pair); fold direction and piece order; a divider port for regions stacked one above the other; a fallback for a state walled on all four faces; label room for an outer self-loop. In search (§8.11): per-frame incremental re-evaluation, a lower bound to prune rows and kicks, a force-directed relaxation as a candidate generator, and a cheap surrogate cost. Some Tier 2 weights (§8.10) are set by hand rather than fitted. No judged side-by-side against PlantUML and ELK has been done.
- **Drawing**: an ImGui backend; PDF.
- **Highlighting**: the viewer. Geometry carries a generation counter, but no builder reads it yet.
- **ABI and bindings**: from C, entity rows, building and validating a chart, registering columns, writing column data, attributes, and `scav_read_file` and `scav_load_file`.
- **Platforms**: the wasm build and a JavaScript host. The null thread backend it needs exists, but no CI row builds it.
- **Tools**: `scavview` with Lua scripting; an editor; the SCXML plugin. A `.puml` importer and code generators are tools built on the toolkit (§3).

### 14.3 Next

1. **A tool for reporting layout defects.** It shows a rendered chart. The owner highlights flawed regions and annotates each one. The tool writes them out with each region in chart coordinates, the elements under it, and the note, in a form an agent can analyze directly without the image.
2. **Straight runs by construction.** A route that can run straight does, and a route out of a composite turns at most once into its target, built into the stages rather than left to how far the search reaches. Under `fast`, `unfolded`'s run of three states turns at its middle one, where `culled` lays it on one line; a check under `culled` holds it until then.
3. **Continued layout quality work**, starting with the layout items above, fork and join bars that take arrivals on one side and departures on the other, and the defects the tool in item 1 reports.

## 15. Open questions

**Search and objective**
- **Can `fast` close its large-gap basins cheaply?** On bottler, kiln and tcp, `culled` drew clearly better, and its drawings cost much less than `fast`'s. What would let `fast` reach those basins at a small part of `culled`'s cost?
- **Order dependence.** Results depend on tie order: changing only the order in which moves are tried shifts a chart's cost by up to about 18%, and reordering one chart's source lines changed its cost 2.3×. Is that acceptable noise, or should the search be less sensitive to it (a wider beam, restarts, iterated local search over seeds)?
- **Weights.** They are set by hand (§8.10). Fitting them needs `tools/fit.py` to cover every term, and a larger corpus.
- **Does the cost track what readers see?** Only a blind comparison against PlantUML and ELK can say (§8.14). How to blind it when each engine's style gives it away is itself open.
- **Area versus defects.** scav's canvas is larger than PlantUML's on the corpus. Which point on that trade should ship?
- **Repair stages.** Several stages repair earlier ones: the facing pass, the spacing-inflation retry, the seat passes. The router's bend penalty and the cost's bend weight are set independently. Should the router price bends and crossings the way the cost does?
- **Network simplex.** Integer network simplex could do compaction, nudging, or a per-candidate settle. Difference constraints have integral optima, so the reason LP was set aside (§8.15) doesn't apply to them.
- **Build or price?** Which of these should become construction rules rather than search moves or cost terms:
  - port order along a border, by where each far end sits;
  - layering-axis compaction, with rank gaps sized to their contents;
  - which side a label sits on;
  - fold direction and piece order;
  - alignment across fold pieces.
- **Included documents.** Should instances of one included document share one interior layout?

**Layout details**
- How does a builder ask layout to leave a transition unrouted, so it can draw off-page connectors?
- Should the implicit reset of a region that a transition leaves be drawn?
- For regions stacked one above the other, how does the divider port's boundary node get onto the face toward the divider?
- Should a transition leaving a concurrent region see the sibling region's routes as obstacles?
- Should Eades–Lin–Smyth cycle breaking replace the depth-first walks?
- Should the grid coarsen to 1/8 pt? Text-heavy synthetic charts already reach the edge of the coordinate domain.
- Which shaping engine for right-to-left text?

**Model and API**
- Do authored hints lower to the search's pin records or to separate columns, and are they a cost tier of their own (§8.12)?
- Do elements need durable ids, so identity survives a rename across branches?
- Should `scav_layout_run` validate the chart itself, or require a validated one?
- Should loading split into a parse step the app can run off-thread, plus an attach step?
- Undo and redo: arena snapshots, or a command buffer with inverses?
- Where does the registry of known attribute keys live, and do plugins register their own?
- Is the native ImGui viewer still wanted, given its dependencies (ImGui, Lua, sol2), or is the browser `DrawList` path enough?
- How does `selftest` run under wasm, and does wasm stay single-threaded?

**Unverified claims**
- We found no diagram-routing work that does history-based negotiated congestion with rip-up and reroute. That is an unconfirmed absence, not a claim of novelty.
- We found no published topology-shape-metrics runtimes at 1,000–2,000 nodes. Setting it aside (§8.15) rests on a survey statement.
- `textLength` support is patchy outside browsers (Inkscape, librsvg, resvg). Test before relying on it.

## 16. Licensing

We want scav to be usable anywhere, so it will be permissively licensed (MIT or Apache-2.0), and that rules out building on the existing layout engines. The table gives each one's license as read from its LICENSE file; GitHub's detected license is wrong for all four.

| | License | |
|---|---|---|
| ELK | `EPL-2.0 OR GPL-3.0-or-later` | Java only; no native port |
| Adaptagrams (libavoid, libcola, libvpsc, …) | LGPL-2.1-or-later | dynamic linking only, or Monash's commercial license |
| OGDF | GPL-2.0/3.0 | its exception is outbound-only |
| Graphviz ≥14.1.4 | EPL-2.0, no Secondary License | permissive enough, but `dot` is weak on compound graphs |

The bundled font is JetBrains Mono 2.304 Regular under OFL-1.1 (`assets/font/OFL.txt`). It is an input to layout's hash, so it ships inside the library (§11, §12).

Several of the same algorithms have permissive reimplementations, so read these rather than Adaptagrams:

| What | Where | License |
|---|---|---|
| Rectilinear routing | MSAGL `Routing/Rectilinear` (C#), msagljs (TS) | MIT |
| Grid routing, small | WebCola `gridrouter.ts` | MIT |
| VPSC and overlap removal | WebCola `vpsc.ts`, `rectangle.ts` | MIT |
| Cluster-aware VPSC/QPSC | MSAGL `ProjectionSolver`, `OverlapRemoval` | MIT |
| Sugiyama in C++ | bigno78/drag (no compound support) | BSD-3 |
| Compound layered layout | dagre (JS) | MIT |
| Polygon offsetting | Clipper2 | Boost-1.0 |

`stb_rect_pack.h` is permissive, but its skyline packing doesn't preserve order, so sibling packing (§8.5) can't use it.

We found no maintained, permissively licensed native orthogonal router, and nothing permissive in C++ that does compound layout. That is why scav implements its own layout from the papers.

Don't vendor `libnest2d` (LGPL-3.0), OGDF (GPL) or Graphviz's `textspan_lut.c` (EPL-2.0). Reading their approach is fine.
