//! Keyboard regressions for the preset/output selector popup
//! (crates/saucefx-ui/ui/selectors.slint). These dispatch real Slint
//! `WindowEvent::KeyPressed` events at the focused control and read the same
//! window properties the UI paints, so a source-substring change cannot satisfy
//! them.
//!
//! The winit/software backend allows one platform per process; each scenario
//! builds its own offscreen window like `interaction.rs` does.

use saucefx_ui::AppWindow;
use saucefx_ui::binding::{MenuRow, UiBinding};
use slint::platform::software_renderer::{MinimalSoftwareWindow, RepaintBufferType};
use slint::platform::{Platform, PlatformError, WindowAdapter, WindowEvent};
use slint::{ComponentHandle, PhysicalSize};
use std::cell::RefCell;
use std::rc::Rc;
use std::time::Duration;

struct Offscreen(Rc<MinimalSoftwareWindow>);

impl Platform for Offscreen {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, PlatformError> {
        Ok(self.0.clone())
    }
}

struct View {
    screen: Rc<MinimalSoftwareWindow>,
    window: AppWindow,
    binding: Rc<RefCell<UiBinding>>,
}

impl View {
    fn new() -> Self {
        let screen = MinimalSoftwareWindow::new(RepaintBufferType::NewBuffer);
        slint::platform::set_platform(Box::new(Offscreen(screen.clone()))).unwrap();
        screen.set_size(PhysicalSize::new(1040, 568));
        let window = AppWindow::new().unwrap();
        window.set_screen_width(1040.0);
        window.set_screen_height(568.0);
        window.show().unwrap();
        window
            .window()
            .dispatch_event(WindowEvent::WindowActiveChanged(true));
        let binding = UiBinding::install(&window);
        Self {
            screen,
            window,
            binding,
        }
    }

    /// Install a fixed output catalog so row indices, labels and the disabled
    /// row are known. `Charlie` is the disabled row every skip test leans on.
    fn install_output_catalog(&self, selected: usize) {
        let outputs = vec![
            MenuRow::group("OUTPUTS"),
            MenuRow::output("Alpha", "", "alpha", "", true),
            MenuRow::output("Bravo", "", "bravo", "", true),
            MenuRow::output("Charlie", "", "charlie", "", false), // disabled
            MenuRow::output("Cluster", "", "cluster", "", true),
            MenuRow::output("Delta", "", "delta", "", true),
            MenuRow::output("Echo", "", "echo", "", true),
            MenuRow::output("Foxtrot", "", "foxtrot", "", true),
            MenuRow::output("Golf", "", "golf", "", true),
        ];
        self.binding
            .borrow_mut()
            .install_catalog(vec![], vec![], outputs, selected);
        self.binding.borrow().sync(&self.window);
        settle();
    }

    /// Install an arbitrary output catalog so tests can build lists the
    /// fixed catalog cannot express (long runs of disabled rows, matches
    /// far ahead of the highlight).
    fn install_custom_output_catalog(&self, outputs: Vec<MenuRow>, selected: usize) {
        self.binding
            .borrow_mut()
            .install_catalog(vec![], vec![], outputs, selected);
        self.binding.borrow().sync(&self.window);
        settle();
    }

    /// Open the output menu through the host toggle so the popup is created and
    /// focused, then let the layout/focus pass land. The popup is an `if`
    /// instance: Slint creates and runs its `init` on the next render pass, so
    /// the open must be followed by one frame before the highlight is readable.
    fn open_output_menu(&self) {
        self.window.invoke_output_toggle();
        self.frame();
    }

    /// Run one software-renderer frame, which is what materialises conditional
    /// popup instances (and their `init`) in the headless platform.
    fn frame(&self) {
        settle();
        let size = self.screen.size();
        let mut pixels = vec![
            slint::platform::software_renderer::PremultipliedRgbaColor::default();
            (size.width * size.height) as usize
        ];
        self.screen.request_redraw();
        self.screen.draw_if_needed(|renderer| {
            renderer.render(&mut pixels, size.width as usize);
        });
        settle();
    }

    fn key(&self, text: &str) {
        self.window
            .window()
            .dispatch_event(WindowEvent::KeyPressed { text: text.into() });
        settle();
    }

    fn highlight(&self) -> i32 {
        self.window.get_output_highlight()
    }

    /// Click the output selector's trigger box. Its centre, from the shell
    /// layout constants: x = pad 18 + preset 494.5 + gap 13 + half of
    /// 494.5; y = shell 1 + header 52 + pad-top 14 + heading 14 + gap 6 +
    /// half of the 42px select box.
    fn click_output_trigger(&self) {
        let position = slint::LogicalPosition::new(772.75, 108.0);
        let button = slint::platform::PointerEventButton::Left;
        self.window
            .window()
            .dispatch_event(WindowEvent::PointerPressed { position, button });
        self.window
            .window()
            .dispatch_event(WindowEvent::PointerReleased { position, button });
        settle();
    }
}

fn settle() {
    slint::platform::update_timers_and_animations();
}

// Key codes (i-slint-common key_codes.rs): Up/Down arrows, PageUp/PageDown,
// Return and Space. Typeahead uses ordinary printable characters.
const KEY_UP: &str = "\u{f700}";
const KEY_DOWN: &str = "\u{f701}";
const KEY_PAGE_UP: &str = "\u{f72c}";
const KEY_PAGE_DOWN: &str = "\u{f72d}";
const KEY_RETURN: &str = "\u{000a}";
const KEY_SPACE: &str = "\u{0020}";
const KEY_ESCAPE: &str = "\u{1b}";

/// PageDown/PageDown walk a page of selectable rows and skip the disabled
/// Charlie row. From Alpha (row 1) a downward page lands on Foxtrot (row 7):
/// Alpha -> Bravo -> Delta (skips Charlie) -> Echo -> Foxtrot -> Golf is five
/// selectable steps, and the fifth lands on Foxtrot.
#[test]
fn page_down_moves_a_page_and_skips_disabled_rows() {
    let view = View::new();
    view.install_output_catalog(1); // Alpha highlighted on open
    view.open_output_menu();
    assert_eq!(view.highlight(), 1, "menu should open on the selected row");
    view.key(KEY_PAGE_DOWN);
    assert_eq!(
        view.highlight(),
        7,
        "PageDown should step a page of selectable rows, skipping Charlie"
    );
    // PageUp walks back the same page and lands on Alpha (row 1): Foxtrot ->
    // Echo -> Delta -> Bravo (skips Charlie) -> Alpha is five selectable steps
    // back. If Charlie were enabled the page would land on Bravo instead, so
    // landing on Alpha proves the disabled row was skipped.
    view.key(KEY_PAGE_UP);
    assert_eq!(
        view.highlight(),
        1,
        "PageUp should step a page back, skipping Charlie"
    );
}

/// Typeahead jumps to the next enabled row whose label starts with the typed
/// prefix, case-insensitively, and skips the disabled Charlie row: 'c' from
/// Alpha lands on Cluster (row 4), not the disabled Charlie (row 3).
#[test]
fn typeahead_jumps_to_the_next_matching_enabled_row() {
    let view = View::new();
    view.install_output_catalog(1); // Alpha highlighted on open
    view.open_output_menu();
    view.key("c");
    assert_eq!(
        view.highlight(),
        4,
        "'c' should skip disabled Charlie and land on Cluster"
    );
    // A second 'c' extends the prefix to "cc", which no row starts with, so the
    // highlight stays put (a non-matching prefix keeps the current row).
    let before = view.highlight();
    view.key("c");
    assert_eq!(
        view.highlight(),
        before,
        "a prefix with no further match keeps the current row"
    );
}

/// A prefix that matches nothing keeps the current highlight.
#[test]
fn typeahead_non_matching_prefix_keeps_the_current_row() {
    let view = View::new();
    view.install_output_catalog(1); // Alpha highlighted on open
    view.open_output_menu();
    let before = view.highlight();
    view.key("z"); // no row starts with z
    assert_eq!(
        view.highlight(),
        before,
        "an unmatched prefix must not move the highlight"
    );
    // Navigation also resets the prefix, so a later matching key starts fresh.
    view.key(KEY_DOWN);
    view.key("d");
    assert_eq!(view.highlight(), 5, "'d' after a reset lands on Delta");
}

/// Space activates the highlighted row exactly like Return: the menu closes and
/// the highlighted row becomes the selected output.
#[test]
fn space_activates_the_highlighted_row() {
    let view = View::new();
    view.install_output_catalog(1); // Alpha highlighted on open
    view.open_output_menu();
    view.key("d"); // jump to Delta (row 5)
    assert_eq!(view.highlight(), 5);
    view.key(KEY_SPACE);
    settle();
    assert!(
        !view.binding.borrow().output_menu_open(),
        "Space should activate the row and close the menu"
    );
    assert_eq!(
        view.binding.borrow().output_name(),
        "Delta",
        "Space should select the highlighted row"
    );
}

/// Return still activates the highlighted row (regression guard for the Space
/// change sharing the same branch).
#[test]
fn return_activates_the_highlighted_row() {
    let view = View::new();
    view.install_output_catalog(1);
    view.open_output_menu();
    view.key("e"); // Echo (row 6)
    assert_eq!(view.highlight(), 6);
    view.key(KEY_RETURN);
    settle();
    assert!(!view.binding.borrow().output_menu_open());
    assert_eq!(view.binding.borrow().output_name(), "Echo");
}

/// Up-arrow on the closed trigger opens the popup with the LAST enabled row
/// highlighted, mirroring how Down-arrow opens on the selected row.
#[test]
fn up_arrow_on_the_trigger_opens_on_the_last_enabled_row() {
    let view = View::new();
    view.install_output_catalog(1);
    // Open then dismiss with Escape so focus returns to the trigger with the
    // menu closed - the state the Up-arrow behaviour targets.
    view.open_output_menu();
    view.key(KEY_ESCAPE);
    settle();
    assert!(
        !view.binding.borrow().output_menu_open(),
        "Escape should close the menu"
    );
    assert!(
        view.window.get_output_selector_focused(),
        "Escape should return focus to the output trigger"
    );
    let last = view.window.get_output_last_enabled();
    assert_eq!(last, 8, "the catalog's last enabled row is Golf");
    // Up-arrow on the focused trigger opens from the bottom.
    view.key(KEY_UP);
    settle();
    assert!(
        view.binding.borrow().output_menu_open(),
        "Up-arrow should open the menu"
    );
    assert_eq!(
        view.highlight(),
        last,
        "Up-arrow should highlight the last enabled row"
    );
    // Down-arrow on the closed trigger still opens on the selected row (the
    // override must not leak into a later open).
    view.key(KEY_ESCAPE);
    settle();
    view.key(KEY_DOWN);
    settle();
    assert_eq!(
        view.highlight(),
        1,
        "a later open lands on the selected row, not the last"
    );
}

/// Typeahead scans the whole list, not just a few rows ahead: Zebra sits ten
/// rows past the selected row, beyond any fixed-depth unroll, and 'z' must
/// still find it.
#[test]
fn typeahead_finds_a_match_more_than_eight_rows_ahead() {
    let view = View::new();
    let mut outputs = vec![
        MenuRow::group("OUTPUTS"),
        MenuRow::output("Alpha", "", "alpha", "", true),
    ];
    for i in 1..=9 {
        outputs.push(MenuRow::output(
            &format!("Filler{i}"),
            "",
            &format!("filler{i}"),
            "",
            true,
        ));
    }
    outputs.push(MenuRow::output("Zebra", "", "zebra", "", true));
    view.install_custom_output_catalog(outputs, 1); // Alpha highlighted on open
    view.open_output_menu();
    view.key("z");
    assert_eq!(
        view.highlight(),
        11,
        "'z' should find Zebra ten rows ahead, not stay on Alpha"
    );
}

/// Arrow stepping skips a run of more than four consecutive non-selectable
/// rows: six disabled rows between Alpha and Echo must not stall Down.
#[test]
fn arrow_step_skips_a_long_run_of_disabled_rows() {
    let view = View::new();
    let mut outputs = vec![
        MenuRow::group("OUTPUTS"),
        MenuRow::output("Alpha", "", "alpha", "", true),
    ];
    for i in 1..=6 {
        outputs.push(MenuRow::output(
            &format!("Dead{i}"),
            "",
            &format!("dead{i}"),
            "",
            false,
        ));
    }
    outputs.push(MenuRow::output("Echo", "", "echo", "", true));
    view.install_custom_output_catalog(outputs, 1);
    view.open_output_menu();
    view.key(KEY_DOWN);
    assert_eq!(
        view.highlight(),
        8,
        "Down should skip six disabled rows and land on Echo"
    );
}

/// PageDown clamps at the last selectable row instead of wrapping to the
/// top: from Alpha the first page lands on Foxtrot, the second clamps to
/// Golf, and further PageDowns stay on Golf.
#[test]
fn page_down_clamps_at_the_last_row() {
    let view = View::new();
    view.install_output_catalog(1);
    view.open_output_menu();
    view.key(KEY_PAGE_DOWN);
    assert_eq!(view.highlight(), 7, "first page lands on Foxtrot");
    view.key(KEY_PAGE_DOWN);
    assert_eq!(
        view.highlight(),
        8,
        "second page clamps to the last row, Golf"
    );
    view.key(KEY_PAGE_DOWN);
    assert_eq!(
        view.highlight(),
        8,
        "PageDown on the last row stays, it does not wrap"
    );
    view.key(KEY_PAGE_UP);
    assert_eq!(
        view.highlight(),
        2,
        "PageUp from the last row pages back five selectable rows to Bravo"
    );
}

/// A list with fewer than five selectable rows clamps both ways: PageDown
/// from Alpha lands on Bravo (the last selectable row, skipping the
/// disabled Charlie) instead of wrapping, and PageUp returns to Alpha.
#[test]
fn page_keys_clamp_on_a_short_list() {
    let view = View::new();
    view.install_custom_output_catalog(
        vec![
            MenuRow::group("OUTPUTS"),
            MenuRow::output("Alpha", "", "alpha", "", true),
            MenuRow::output("Bravo", "", "bravo", "", true),
            MenuRow::output("Charlie", "", "charlie", "", false),
        ],
        1,
    );
    view.open_output_menu();
    view.key(KEY_PAGE_DOWN);
    assert_eq!(
        view.highlight(),
        2,
        "PageDown on a short list clamps to the last selectable row"
    );
    view.key(KEY_PAGE_UP);
    assert_eq!(
        view.highlight(),
        1,
        "PageUp on a short list clamps to the first selectable row"
    );
}

/// The typeahead prefix resets ~500ms after the last keystroke: 'e' lands
/// on Echo, and after the idle interval 'd' starts a fresh prefix and lands
/// on Delta instead of extending the stale prefix to "ed" (no match).
/// The offscreen platform runs on the real clock, so a sleep past the
/// interval plus a settle fires the reset timer; the mock-clock testing
/// backend is not usable here (one platform per process, hunk scope).
#[test]
fn typeahead_prefix_resets_after_the_idle_interval() {
    let view = View::new();
    view.install_output_catalog(1);
    view.open_output_menu();
    view.key("e");
    assert_eq!(view.highlight(), 6, "'e' lands on Echo");
    std::thread::sleep(Duration::from_millis(700));
    settle();
    view.key("d");
    assert_eq!(
        view.highlight(),
        5,
        "'d' after the idle interval starts a fresh prefix and lands on Delta"
    );
}

/// A mouse open after an Up-arrow open lands on the selected row, not the
/// last one: the mouse path clears the open-direction global just like the
/// keyboard open paths do, so no stale -2 can leak into a mouse open.
#[test]
fn mouse_open_after_up_arrow_lands_on_the_selected_row() {
    let view = View::new();
    view.install_output_catalog(1);
    view.open_output_menu();
    view.key(KEY_ESCAPE);
    settle();
    assert!(
        view.window.get_output_selector_focused(),
        "Escape should return focus to the output trigger"
    );
    view.key(KEY_UP); // opens from the bottom
    assert_eq!(view.highlight(), 8, "Up-arrow opens on the last row");
    view.key(KEY_ESCAPE);
    settle();
    view.click_output_trigger();
    assert!(
        view.binding.borrow().output_menu_open(),
        "mouse click should open the menu"
    );
    assert_eq!(
        view.highlight(),
        1,
        "mouse open lands on the selected row, not the last"
    );
}

/// The invariant the Up handler guarantees by construction: the -2 it
/// parks either reaches a popup's init or is cleared by the handler
/// itself, so no parked override can ever survive into a later open.
/// Across repeated Up-arrow opens, every mouse open still lands on the
/// selected row — the override never accumulates or leaks.
#[test]
fn mouse_open_stays_on_the_selected_row_across_repeated_up_arrows() {
    let view = View::new();
    view.install_output_catalog(1);
    view.open_output_menu();
    view.key(KEY_ESCAPE);
    settle();
    assert!(
        view.window.get_output_selector_focused(),
        "Escape should return focus to the output trigger"
    );
    for cycle in 1..=2 {
        view.key(KEY_UP); // opens from the bottom
        assert_eq!(
            view.highlight(),
            8,
            "cycle {cycle}: Up-arrow opens on the last row"
        );
        view.key(KEY_ESCAPE);
        settle();
        view.click_output_trigger();
        assert!(
            view.binding.borrow().output_menu_open(),
            "cycle {cycle}: mouse click should open the menu"
        );
        assert_eq!(
            view.highlight(),
            1,
            "cycle {cycle}: mouse open lands on the selected row, not the last"
        );
        view.key(KEY_ESCAPE);
        settle();
        assert!(
            view.window.get_output_selector_focused(),
            "cycle {cycle}: Escape should return focus to the output trigger"
        );
    }
}

/// The closed trigger ignores unknown keys and the popup rejects nothing that
/// is a navigation key: Down-arrow still steps one selectable row.
#[test]
fn arrow_keys_still_step_one_row() {
    let view = View::new();
    view.install_output_catalog(1);
    view.open_output_menu();
    view.key(KEY_DOWN);
    assert_eq!(view.highlight(), 2, "Down steps to Bravo");
    view.key(KEY_DOWN);
    assert_eq!(view.highlight(), 4, "Down skips disabled Charlie to Delta");
    view.key(KEY_UP);
    assert_eq!(view.highlight(), 2, "Up steps back to Bravo");
}
