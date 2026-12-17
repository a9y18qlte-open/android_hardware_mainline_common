# AGENTS.md - hardware/mainline/common

This repository hosts a collection of independent HAL and utility
implementations for devices running a mainline Linux kernel. Each component
lives under its own directory (mostly `interfaces/<domain>/<name>/`, plus a
few standalone tools such as `grub/`, `bdaddr/`, `tablet2multitouch/`).

Part of the mainline repository set. Map of all repos:
`vendor/mainline/docs/REPOSITORIES.md`.

## Read the component's own guidance first

Most components have their own `AGENTS.md` with module-specific guidance
(architecture, invariants, build targets, properties), and some also an
`INITIAL_IMPLEMENTATION.md`. Before reading, searching, or changing any
file inside a component directory, list the directory and read its
`AGENTS.md` in full: this comes before the first look at the code, not
after. Do it again when you move to another component. Many agent tools
only load the `AGENTS.md` of the directory they were started in and its
parents, so do not assume the component's file is already in your context;
it holds rules, such as which files hold the quirks or what must not be
changed, that the code does not show.

## Shared standards

Repository-wide conventions that apply to every component are covered by
the AOSP agent skill series:

- `code-style` -- language style (C++, Rust, Kotlin apps), error handling,
  formatting tools, SPDX headers.
- `git-commit-style` -- commit subject/body/trailer format, `Assisted-by`
  trailers, heredoc authoring.
- `implementing-generic-hals` -- HAL implementation, APEX packaging, naming
  conventions, rebootless update, settings apps, control interfaces,
  wiring into device trees.
- `general` -- agent rules and guidelines, scope of a change, builds,
  references.

Read the relevant skill(s) before writing code or crafting a commit message.
A directory's own `AGENTS.md` and `INITIAL_IMPLEMENTATION.md` (where present)
take precedence over the skills when they say something more specific or
different for that component.

### Commit subject prefix for this repository

The `git-commit-style` skill says to take the prefix from the directory's
agent instructions. For this repository:

```
mainline/common: <path>: <imperative summary>
```

`<path>` is the shortest path that still unambiguously identifies the
component -- trim leading directories that add no disambiguation. For example
use `grub_boot_control`, not `grub/grub_boot_control` (no other component is
named `grub_boot_control`), but use `interfaces/audio/mainline` in full,
since `mainline` alone is ambiguous with `interfaces/vibrator/mainline` and
`interfaces/sensors/mainline`. Check the target directory's `AGENTS.md` if
you're unsure of the exact prefix it uses.

A well-known leading path segment may be replaced with its documented alias,
to shorten the subject further without losing meaning:

| Segment      | Alias  |
|--------------|--------|
| `interfaces` | `intf` |

For example, `interfaces/audio/mainline` may be written as
`intf/audio/mainline`. Only use an alias from this table -- do not invent
one-off abbreviations.

## Repository-specific docs in `docs/`

Two documents remain in `docs/` because they are specific to this
repository's review workflow and have not been absorbed into the skill
series:

- `docs/REVIEW.md` -- the SOP for reviewing a contributed commit, whether
  it's someone else's patch or your own before it goes to a human.
- `docs/FIXUPS.md` -- the SOP for closing a compliance gap in a commit that
  is already merged, without rewriting history.

## Caveats

- Always keep every components here general-purpose, never directly or indirectly limit the functionality to specific hardware or platform.
- Inform the user to let you run the review SOP on new changes, and paste the review feedback to the description field on submission page, if they would like to submit these to the upstream.
