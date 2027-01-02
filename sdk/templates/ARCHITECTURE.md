# ARCHITECTURE.md — Separation of Concerns

Defines how responsibilities are layered so features compose like building blocks instead of piling conditions into mega-functions or a single global state struct.

## Layered Building Blocks

Dependencies flow strictly downward — lower layers never import or know about upper layers:

1. **Core / Domain (`src/core/`, `src/io/`, `src/net/`, ...)**
   - Headless logic and encapsulated linear resource wrappers.
   - No UI toolkit types, no layout math, and no widget state.
   - Keep domain operations reusable across CLI, desktop, and mobile targets.
   - **Storage vs. Transport:** keep persistence separate from wire protocols:
     - **Storage (`store.ce`, `*_store.ce`):** owns file formats, load/save, upsert, and domain invariants — no HTTP status codes or JSON/wire parsing.
     - **Transport (`*_server.ce`, `http.ce`, `socket.ce`):** owns sockets, routing, and wire parsing/serialization — calls storage APIs instead of mutating persisted rows directly.

2. **Reusable Widgets (`src/ui/ui_*.ce`)** *(for GUI apps)*
   - Self-contained controls (e.g. list picker, text input, scrollbar).
   - Each widget owns its state struct and its `*_draw`, `*_click`, `*_key` functions, returning a `choice` outcome (handled exhaustively) rather than magic `int` codes.
   - Widgets never touch domain stores, networking, or app-wide state.

3. **Views (`src/ui/view_*.ce`)** *(for GUI apps)*
   - One module per tab/screen or overlay drawer.
   - Each view owns its own state struct (scroll offset, filter box, local selection) instead of adding flat fields to a global `AppState`.

4. **App Shell (`src/ui/gui.ce` or `src/main.ce`)**
   - Thin frame/service loop, composition root, and event router only.
   - Route input in priority order, stopping at the first handler that returns `Handled`:

     ```text
     active modal -> focused widget -> active view -> global shortcuts
     ```

## Adding Features (Stop & Place Rule)

Before adding code, decide which layer owns it:

- **Shared actions, not inline logic:** domain actions live in callable functions — never duplicated across keyboard, mouse, CLI, and network handlers.
- **No flat god-state growth:** before adding a field to the top-level state struct or a branch to a giant event handler, check whether it belongs inside a widget struct, a view struct, or a domain action.
- **Spot mega-dispatchers early:** stop and extract a helper module or context struct if a function:
  - mixes more than 2 concerns (e.g. text editing + scrolling + I/O, or HTTP/JSON parsing + DB mutation + domain rules), or
  - takes ~6+ mutable pointers, or
  - repeats `if (state.tab == ...)` blocks for per-tab side effects.
- **Extract touched seams incrementally:** when a change touches an overgrown seam, extract that small self-contained piece into its own `.ce` module rather than growing it further.

## Direction for Refactoring

- Keep storage/network/OS resource wrappers in dedicated `src/io/` and `src/net/` modules.
- Group runtime service pointers into a cohesive context struct passed to thin action helpers.
- Split large multi-path functions (distinct user/role flows, duplicated save/serialize blocks, mode-switching branches) into small, single-purpose helpers with clear `choice` contracts.
