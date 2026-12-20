# grabkvm

Shares one machine's keyboard, mouse and clipboard with others over the network. The
server shares its input; clients receive it. Today the server runs on Linux and the client
on macOS, but the goal is a server and a client for every OS: keep code and docs
role-based ("server", "client") and name an OS only where something is specific to it.

Build, checks and layout are described in README.md (Development).

## Code style

Enforced by tools: `make format` applies `.clang-format` (layout, braces), `make lint`
checks `.clang-tidy` (naming, braces). Run both before committing; `make format-check` is
the read-only form. `make lint` only covers the sources the current OS builds, so the
macOS client is checked on a Mac. File order and blank lines inside functions are not
checked by any tool; follow the rules below.

### Naming

| What | Style | Example |
|---|---|---|
| Public functions (declared in a header, external linkage) | PascalCase | `ConnSend`, `PskLoad` |
| Private functions (`static`, file-local) | camelCase | `handleKey`, `writeAll` |
| Types (typedefs, structs, enums) | PascalCase | `Conn`, `WireEvent`, `Device` |
| Struct fields | PascalCase | `c->Fd`, `ev.Type` |
| File-scope `static` variables (private to the file) | `s_` + snake_case | `s_conn`, `s_verbose` |
| File-scope globals (no `static`, visible to other files) | PascalCase | none today |
| Constants: macros, enum values, `const` tables | CAPS_CASE_WITH_UNDERSCORES | `CLIP_MAX`, `MSG_HELLO`, `KEYMAP` |
| Function locals (including `static` locals) and parameters | camelCase, no prefix | `bindAddr`, `skipConcealed` |

Prefer `static` file variables reached through functions over globals. clang-tidy can't
tell a `static` file variable from a global, so it accepts either `s_snake_case` or
PascalCase there; matching the name to the linkage is up to you. Functions defined in
Objective-C (`clipboard_macos.m`) and called from C are public and follow the same rules.

### Layout

- A space between the function name and `(` in declarations and definitions, none at call
  sites, so searching `Name (` finds the definition and `Name(` the callers:
  `int ConnSend (Conn *c, ...) {` vs `ConnSend(&s_conn, ...)`. (Function-like macros are
  the exception: C requires `#define K(a, b)` with no space.)
- Opening braces, brackets and parens go on the same line as the declaration or statement.
- `case` labels are indented one level inside their `switch`.
- No single-line statements: every `if`, `else`, `for`, `while` and `do` body goes in
  braces on its own lines, and so does every `case` body.
- Keep functions shallow: at most three nested blocks inside a function body (a `switch`
  and its `case` count as two). Prefer early returns, `continue`, and small helper
  functions over deeper nesting. Multiple exits from a function are fine and preferred
  to nested conditions: long, skinny code over deeply indented code.
- Inside a function, separate steps with a blank line (setup, a loop, the checks before
  the work, the work, cleanup). Short single-step functions need none, and a blank line
  never directly follows `{` or precedes `}`.
- Prefer short lines (limit 100). When a call or declaration doesn't fit, break after the
  opening paren and indent the arguments one level, one per line.
- 4-space indent, no tabs (except in the Makefile).

### File order

Every `.c` file follows this order. Within each group, sort A–Z. A plain ASCII sort puts
PascalCase (public) names before camelCase (private) ones. Enum values and struct fields
keep their order, since it carries meaning (numbering, memory layout), and C's
declare-before-use wins where it conflicts (`s_conns` before the pointers into it).

1. Header comment: what the file is, and which OS if it is platform-specific.
2. Feature-test macros (`_GNU_SOURCE`).
3. Includes: own header, other project headers, system `<...>`, third-party, then
   platform `#if` includes.
4. Constants: `#define`s, then enums, then `const` tables.
5. Types.
6. File state: every `s_` variable, all here at the top, not next to the code using it.
7. Declarations of every private (`static`) function. Platform-only ones go inside the
   same `#if` as their definitions.
8. Function sections, introduced by `// ---------------------------------------------------------------- name`
   and ordered A–Z by name.
9. A `main` section last, if the file has one: `usage()`, then `main()`.

Headers use the same order without file state and private declarations; their public
declarations are grouped under the same section names, in the same order, as the `.c` file.
