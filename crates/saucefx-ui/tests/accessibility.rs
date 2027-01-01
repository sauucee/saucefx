//! Accessibility contract against the real .slint sources.
//!
//! Why this is a source-level test: Slint builds the runtime accessibility
//! tree inside the window backend (i-slint-backend-winit + accesskit). The
//! headless harness in this crate (`bindings.rs`, MockEngine) exercises the
//! UiBinding logic and never instantiates a window, so accessibility state
//! is not observable from a headless test. This file therefore enforces the
//! contract at the source level, the same way `layout.rs` pins geometry.
//!
//! What it pins:
//! 1. Every interactive primitive (TouchArea, FocusScope, TextInput, Slider,
//!    Button, CheckBox, Switch, ComboBox, LineEdit) carries a non-empty
//!    `accessible-label`, unless it is one of the intentional role-less
//!    exceptions in `ROLE_LESS` (backdrops and dismiss layers, pointer
//!    mirrors of an annotated FocusScope, modal focus traps, the window drag
//!    area). A new control without a label fails this test.
//! 2. Every element that declares `accessible-role` also declares a
//!    non-empty `accessible-label` (the Slint compiler enforces this at
//!    build time; this keeps the sources honest before CI compiles).
//! 3. The settings theme row exposes radio-group / radio-button semantics
//!    with the checked state (fix/048).
//!
//! Manual test procedure (runtime announcements, not headlessly testable):
//!
//! Slint maps these properties through accesskit; verify with a screen
//! reader on a real window (never on CI, and not on the owner's machine
//! while it is in use):
//! 1. Linux + Orca (AT-SPI): launch the app and tab through the main window:
//!    - the power pill announces as a switch ("Enable audio processing",
//!      on/off),
//!    - the header buttons announce "Settings", "Minimize", "Close",
//!    - each selector announces as a combobox with its current value,
//!    - effect rows announce as sliders with their 0..10 value,
//!    - EQ bands announce as sliders with their dB values, and the reset
//!      control announces as the "Reset equalizer" button,
//!    - the compact-screen scroll sliders announce their scroll labels.
//! 2. Open Settings: the theme row announces as the "Theme" radio group with
//!    Dark / Light radio buttons whose checked state follows the selection;
//!    the accent swatches announce as the "Accent color" radio group; the
//!    custom-accent field announces "Custom accent".
//! 3. Open the preset menu: rows announce with their entry labels; the
//!    selected row's checkmark is visual only — the trigger combobox value
//!    carries the current selection for assistive technology.
//! 4. Windows + Narrator / macOS + VoiceOver: same walkthrough; the
//!    accesskit backends expose the same Slint properties.

use std::fs;
use std::path::Path;

/// The .slint sources of the UI crate, in a stable order.
const UI_FILES: &[&str] = &[
    "app-window.slint",
    "effects.slint",
    "equalizer.slint",
    "header.slint",
    "palette.slint",
    "save-preset.slint",
    "selectors.slint",
    "settings.slint",
    "spectrum.slint",
    "toast.slint",
];

/// Element types that are interactive and therefore must carry a label.
const INTERACTIVE: &[&str] = &[
    "TouchArea",
    "FocusScope",
    "TextInput",
    "Slider",
    "Button",
    "CheckBox",
    "Switch",
    "ComboBox",
    "LineEdit",
];

/// Interactive elements that intentionally carry no `accessible-label`,
/// keyed by (file, element name) with the exact expected count. Each entry
/// is a surface that must not be exposed to assistive technology as a
/// control: backdrops / dismiss layers (a role would announce them as
/// activatable), pointer mirrors of an annotated FocusScope (the scope
/// carries the semantics), modal focus traps, and the window drag area.
/// A new interactive control means giving it a label; only extend this list
/// for a genuinely non-control surface, and update the count.
const ROLE_LESS: &[(&str, &str, usize)] = &[
    // Full-window menu-dismiss layer, the settings / save / first-listen
    // backdrops, the boot-overlay blocker, and the pointer mirrors of the
    // annotated first-listen buttons.
    ("app-window.slint", "", 4),
    ("app-window.slint", "backdrop-ta", 1),
    ("app-window.slint", "save-backdrop", 1),
    ("app-window.slint", "hint-decline-ta", 1),
    ("app-window.slint", "hint-accept-ta", 1),
    // Compact wheel input mirrors the two labeled pan sliders.
    ("app-window.slint", "wheel-pan", 1),
    // Keyboard trap for the labeled Retry/Quit pointer controls.
    ("app-window.slint", "boot-keys", 1),
    // Pointer mirror of the annotated effect-row slider.
    ("effects.slint", "touch", 1),
    // Pointer mirrors of the annotated reset / band FocusScopes.
    ("equalizer.slint", "reset-ta", 1),
    ("equalizer.slint", "touch", 1),
    // Pointer mirrors of the annotated GlyphButton / PowerPill FocusScopes
    // and the window drag area.
    ("header.slint", "touch", 1),
    ("header.slint", "ta", 1),
    ("header.slint", "drag-area", 1),
    // Modal focus trap, the card click-catcher, the pointer mirrors of the
    // annotated dialog buttons, and the hover catcher behind the field.
    ("save-preset.slint", "fs", 1),
    ("save-preset.slint", "card-block", 1),
    ("save-preset.slint", "close-ta", 1),
    ("save-preset.slint", "hover-ta", 1),
    ("save-preset.slint", "cancel-ta", 1),
    ("save-preset.slint", "save-ta", 1),
    // Pointer mirror of the annotated combobox trigger and the menu popup's
    // keyboard-navigation scope (the rows carry their own labels).
    ("selectors.slint", "ta", 1),
    ("selectors.slint", "keyboard", 1),
    // Modal focus trap and the card click-catcher.
    ("settings.slint", "fs", 1),
    ("settings.slint", "card-block", 1),
];

fn ui(name: &str) -> String {
    let path = Path::new(env!("CARGO_MANIFEST_DIR")).join("ui").join(name);
    fs::read_to_string(&path).unwrap_or_else(|error| panic!("read {path:?}: {error}"))
}

/// Blank out string literals and `//` comments while preserving length and
/// newlines, so the structural scan below cannot be confused by braces,
/// semicolons, or comment markers inside strings.
fn blank_noise(src: &str) -> String {
    let bytes = src.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        match bytes[i] {
            b'"' => {
                out.push(b'"');
                i += 1;
                while i < bytes.len() && bytes[i] != b'"' {
                    if bytes[i] == b'\\' && i + 1 < bytes.len() {
                        out.push(b' ');
                        out.push(b' ');
                        i += 2;
                        continue;
                    }
                    out.push(b' ');
                    i += 1;
                }
                if i < bytes.len() {
                    out.push(b'"');
                    i += 1;
                }
            }
            b'/' if i + 1 < bytes.len() && bytes[i + 1] == b'/' => {
                while i < bytes.len() && bytes[i] != b'\n' {
                    out.push(b' ');
                    i += 1;
                }
            }
            _ => {
                out.push(bytes[i]);
                i += 1;
            }
        }
    }
    String::from_utf8(out).expect("slint sources are valid UTF-8")
}

/// One element block found in a .slint source.
struct Frame {
    typ: String,
    name: String,
    line: usize,
    role: bool,
    label: bool,
    label_nonempty: bool,
}

/// Does `word` look like a Slint element type (starts uppercase, no
/// separators)?
fn is_type(word: &str) -> bool {
    let mut chars = word.chars();
    match chars.next() {
        Some(first) if first.is_uppercase() => {
            !word.is_empty() && chars.all(|c| c.is_alphanumeric() || c == '_')
        }
        _ => false,
    }
}

/// Decide whether the text before a `{` opens a named element, and extract
/// type + name. Handles `name := Type {`, `if cond : Type {`,
/// `for x in y : Type {`, plain `Type {`, and component definitions (which
/// are typed as their base). Returns `None` for non-element blocks such as
/// callback bodies.
fn parse_header(header: &str) -> (Option<String>, String) {
    let header = header.trim();
    // `name := Type {` — the `:=` colon is not the type separator.
    if let Some(pos) = header.find(":=") {
        let name = header[..pos].trim().to_string();
        let typ_src = header[pos + 2..].trim();
        if let Some(colon) = typ_src.rfind(':') {
            // A possible `if ... :` / `for ... :` prefix on the right side.
            let after = typ_src[colon + 1..].trim();
            if is_type(after) {
                return (Some(after.to_string()), name);
            }
        }
        if is_type(typ_src) {
            return (Some(typ_src.to_string()), name);
        }
        return (None, name);
    }
    // `if cond : Type {` / `for x in y : Type {` / plain `Type {`.
    if let Some(colon) = header.rfind(':') {
        let after = header[colon + 1..].trim();
        if is_type(after) {
            return (Some(after.to_string()), String::new());
        }
    }
    let last = header.split_whitespace().last().unwrap_or("");
    if is_type(last) {
        return (Some(last.to_string()), String::new());
    }
    (None, String::new())
}

/// Walk the cleaned source with an element stack: every `{` pushes a frame
/// (an element when the header names a type, otherwise a plain block such
/// as a callback body), every `}` pops, and every `;`-terminated statement
/// is attributed to the innermost open frame. Returns one frame per typed
/// element, in source order.
fn scan(src: &str) -> Vec<Frame> {
    let clean = blank_noise(src);
    let mut frames: Vec<Frame> = Vec::new();
    let mut elems: Vec<Frame> = Vec::new();
    let mut stmt = String::new();
    let mut line = 1;
    for c in clean.chars() {
        match c {
            '\n' => {
                stmt.push(c);
                line += 1;
            }
            ';' => {
                let s = stmt.trim();
                if let Some(top) = frames.last_mut() {
                    if s.contains("accessible-role") {
                        top.role = true;
                    }
                    if s.contains("accessible-label") {
                        top.label = true;
                        let after = s.split(':').nth(1).unwrap_or("").trim();
                        top.label_nonempty = !after.is_empty() && after != "\"\"";
                    }
                }
                stmt.clear();
            }
            '{' => {
                let (typ, name) = parse_header(&stmt);
                frames.push(Frame {
                    typ: typ.clone().unwrap_or_default(),
                    name,
                    line,
                    role: false,
                    label: false,
                    label_nonempty: false,
                });
                stmt.clear();
            }
            '}' => {
                if let Some(f) = frames.pop()
                    && !f.typ.is_empty()
                {
                    elems.push(f);
                }
                stmt.clear();
            }
            _ => stmt.push(c),
        }
    }
    elems
}

#[test]
fn every_interactive_control_carries_a_label_or_a_documented_exception() {
    let mut labeled = 0usize;
    let mut unlabeled: Vec<(&'static str, String, usize)> = Vec::new();
    for &file in UI_FILES {
        let src = ui(file);
        for frame in scan(&src) {
            if !INTERACTIVE.contains(&frame.typ.as_str()) {
                continue;
            }
            if frame.label_nonempty {
                labeled += 1;
            } else {
                unlabeled.push((file, frame.name.clone(), frame.line));
            }
        }
    }
    // The inventory as of fix/048: 25 annotated interactive controls. The
    // floor catches removals; additions simply extend the census.
    assert!(
        labeled >= 25,
        "expected at least the 25 annotated interactive controls, found {labeled}"
    );
    for (file, name, line) in &unlabeled {
        let allowed = ROLE_LESS
            .iter()
            .any(|&(f, n, _)| f == *file && n == name.as_str());
        assert!(
            allowed,
            "interactive `{name}` at {file}:{line} has no accessible-label; \
             give it one, or list it in ROLE_LESS with a reason if it is a \
             backdrop, pointer mirror, focus trap, or drag area"
        );
    }
    for &(file, name, expected) in ROLE_LESS {
        let found = unlabeled
            .iter()
            .filter(|(f, n, _)| *f == file && n.as_str() == name)
            .count();
        assert_eq!(
            found, expected,
            "ROLE_LESS entry ({file}, {name}) expected {expected} frame(s), found {found}"
        );
    }
}

#[test]
fn every_role_declaration_carries_a_nonempty_label() {
    for &file in UI_FILES {
        let src = ui(file);
        for frame in scan(&src) {
            if frame.role {
                assert!(
                    frame.label_nonempty,
                    "accessible-role on {} `{}` at {file}:{} has no non-empty accessible-label",
                    frame.typ, frame.name, frame.line
                );
            }
        }
    }
}

#[test]
fn header_labels_pin_exact_accessible_strings() {
    let header = ui("header.slint");
    for needed in [
        "accessible-label: \"Enable audio processing\";",
        "accessible-label: root.glyph == \"gear\" ? \"Settings\" : root.glyph == \"minus\" ? \"Minimize\" : \"Close\";",
        "accessible-role: AccessibleRole.switch;",
    ] {
        assert!(
            header.contains(needed),
            "header.slint must declare `{needed}` exactly (manual-test doc \
             in this file and frontend AppHeader.tsx mirror these strings)"
        );
    }
}

#[test]
fn theme_row_exposes_radio_group_semantics() {
    let settings = ui("settings.slint");
    for needed in [
        "accessible-role: radio-group;",
        "accessible-label: \"Theme\";",
        "accessible-role: radio-button;",
        "accessible-label: segment ? \"Light\" : \"Dark\";",
        "accessible-checkable: true;",
        "accessible-checked: root.light == segment;",
        "accessible-action-default => { self.clicked(); }",
    ] {
        assert!(
            settings.contains(needed),
            "settings.slint must declare `{needed}` on the theme row"
        );
    }
}
