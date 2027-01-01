//! Exercise actual Slint controls offscreen, without a desktop or audio server.
use saucefx_ui::AppWindow;
use saucefx_ui::binding::{MenuRow, PresetFixture, UiBinding};
use slint::platform::software_renderer::{
    MinimalSoftwareWindow, PremultipliedRgbaColor, RepaintBufferType,
};
use slint::platform::{Platform, PlatformError, WindowAdapter, WindowEvent};
use slint::{ComponentHandle, Model, PhysicalSize};
use std::cell::{Cell, RefCell};
use std::rc::Rc;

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
    fn new(width: u32, height: u32) -> Self {
        let screen = MinimalSoftwareWindow::new(RepaintBufferType::NewBuffer);
        slint::platform::set_platform(Box::new(Offscreen(screen.clone()))).unwrap();
        screen.set_size(PhysicalSize::new(width, height));
        let window = AppWindow::new().unwrap();
        window.set_screen_width(width as f32);
        window.set_screen_height(height as f32);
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

    fn frame(&self) -> Vec<(u8, u8, u8)> {
        slint::platform::update_timers_and_animations();
        let size = self.screen.size();
        let mut pixels =
            vec![PremultipliedRgbaColor::default(); (size.width * size.height) as usize];
        self.screen.request_redraw();
        self.screen.draw_if_needed(|renderer| {
            renderer.render(&mut pixels, size.width as usize);
        });
        pixels.iter().map(|p| (p.red, p.green, p.blue)).collect()
    }

    fn scroll(&self, dx: f32, dy: f32) {
        self.window
            .window()
            .dispatch_event(WindowEvent::PointerScrolled {
                position: slint::LogicalPosition::new(180.0, 200.0),
                delta_x: dx,
                delta_y: dy,
            });
        self.frame();
    }

    fn click(&self, x: f32, y: f32) {
        let position = slint::LogicalPosition::new(x, y);
        let button = slint::platform::PointerEventButton::Left;
        self.window
            .window()
            .dispatch_event(WindowEvent::PointerPressed { position, button });
        self.window
            .window()
            .dispatch_event(WindowEvent::PointerReleased { position, button });
    }

    fn key(&self, text: &str) {
        self.window
            .window()
            .dispatch_event(WindowEvent::KeyPressed { text: text.into() });
        self.window
            .window()
            .dispatch_event(WindowEvent::KeyReleased { text: text.into() });
        slint::platform::update_timers_and_animations();
    }
}

#[test]
fn an_idle_window_has_no_toast_wakeups_and_replacements_get_a_full_interval() {
    use slint::platform::{duration_until_next_timer_update, update_timers_and_animations};
    use std::time::Duration;

    struct Clock(Rc<Cell<u64>>);
    impl Platform for Clock {
        fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, PlatformError> {
            Ok(MinimalSoftwareWindow::new(RepaintBufferType::NewBuffer))
        }
        fn duration_since_start(&self) -> Duration {
            Duration::from_millis(self.0.get())
        }
    }
    let clock = Rc::new(Cell::new(0));
    slint::platform::set_platform(Box::new(Clock(clock.clone()))).unwrap();
    let window = AppWindow::new().unwrap();
    let binding = UiBinding::install(&window);
    // Drain deferred property initialization before checking idle wakeups.
    update_timers_and_animations();
    assert_eq!(duration_until_next_timer_update(), None);
    let notify = |text| {
        binding.borrow_mut().show_toast(text);
        binding.borrow().sync(&window);
    };
    notify("First");
    clock.set(2000);
    update_timers_and_animations();
    notify("Second");
    clock.set(2800);
    update_timers_and_animations();
    assert_eq!(window.get_toast_message(), "Second");
    assert!(window.get_toast_visible());
    clock.set(4800);
    update_timers_and_animations();
    assert!(!window.get_toast_visible());
    assert_eq!(duration_until_next_timer_update(), None);
    notify("Third");
    binding.borrow_mut().clear_toast();
    assert_eq!(duration_until_next_timer_update(), None);
}

#[test]
fn eq_hover_and_unchanged_slider_steps_leave_other_controls_alone() {
    let view = View::new(1040, 568);
    let window = &view.window;
    window.invoke_eq_band_changed(17, 12.0);
    window.invoke_effect_changed(1, 10.0);
    let labels = window.get_effect_labels();
    let gains = window.get_eq_gains();
    let curve = window.get_eq_curve();

    for _ in 0..3 {
        window.invoke_eq_band_hovered(17);
        window.invoke_eq_band_changed(17, 11.8);
        window.invoke_eq_band_stepped(17, 1);
        window.invoke_effect_changed(1, 9.8);
        window.invoke_effect_stepped(1, 1);
    }
    assert_eq!(window.get_eq_readout(), "1 kHz · +12 dB");
    assert_eq!(window.get_effect_labels(), labels);
    assert_eq!(window.get_eq_gains(), gains);
    assert_eq!(window.get_eq_curve(), curve);

    window.invoke_eq_band_hovered(4);
    window.invoke_eq_band_blurred(17);
    assert_eq!(window.get_eq_readout(), "50 Hz · 0 dB");
    window.invoke_eq_band_stepped(4, -1);
    assert_eq!(window.get_eq_readout(), "50 Hz · -1 dB");
    assert_ne!(window.get_eq_curve(), curve);
    window.invoke_eq_band_blurred(4);
    assert!(window.get_eq_readout().is_empty());
}

#[test]
fn hiding_mid_drag_releases_the_eq_slider_before_reopening() {
    let view = View::new(1040, 568);
    view.frame();
    let window = &view.window;
    let handle = window.window();
    let gain = || window.get_eq_gains().row_data(17).unwrap();
    let position = |y| slint::LogicalPosition::new(694.0, y);
    handle.dispatch_event(WindowEvent::PointerPressed {
        position: position(429.0),
        button: slint::platform::PointerEventButton::Left,
    });
    handle.dispatch_event(WindowEvent::PointerMoved {
        position: position(394.0),
    });
    let raised = gain();
    assert!(raised > 0.0);

    // Alt+F4 while dragging. The mouse button is released in a different window.
    UiBinding::prepare_to_hide(window);
    window.hide().unwrap();
    window.show().unwrap();
    handle.dispatch_event(WindowEvent::WindowActiveChanged(true));
    handle.dispatch_event(WindowEvent::PointerMoved {
        position: position(475.0),
    });
    assert_eq!(gain(), raised);
    view.click(694.0, 475.0);
    assert!(gain() < 0.0);
}

#[test]
fn hiding_a_focused_save_field_stops_cursor_wakeups_until_reopening() {
    use slint::platform::{duration_until_next_timer_update, update_timers_and_animations};

    let view = View::new(1040, 568);
    let window = &view.window;
    window.invoke_save_opened();
    view.frame();
    assert_eq!(window.get_focus_report(), "save:input");
    assert!(duration_until_next_timer_update().is_some());
    window.invoke_close_clicked();
    assert!(!window.window().is_visible());
    update_timers_and_animations();
    assert_eq!(duration_until_next_timer_update(), None);

    window.show().unwrap();
    window
        .window()
        .dispatch_event(WindowEvent::WindowActiveChanged(true));
    view.frame();
    view.key("Q");
    assert!(view.binding.borrow().save_name().contains('Q'));
}

#[test]
fn held_eq_drag_survives_repeated_positions_and_stops_when_settings_opens() {
    let view = View::new(1040, 568);
    view.frame();
    let window = &view.window;
    let button = slint::platform::PointerEventButton::Left;
    // The reference plot starts at x=324 with 31 equal cells across 655px.
    let x = 324.0 + 17.5 * 655.0 / 31.0;
    let position = |y| slint::LogicalPosition::new(x, y);
    let move_to = |y| {
        window.window().dispatch_event(WindowEvent::PointerMoved {
            position: position(y),
        });
    };
    let gain = || window.get_eq_gains().row_data(17).unwrap();
    move_to(429.0);
    window.window().dispatch_event(WindowEvent::PointerPressed {
        position: position(429.0),
        button,
    });
    move_to(394.0);
    let raised = gain();
    assert!(raised > 0.0);
    move_to(394.1);
    assert_eq!(gain(), raised);
    move_to(465.0);
    let lowered = gain();
    assert!(lowered < 0.0);
    assert_eq!(window.get_eq_readout(), view.binding.borrow().eq_readout());

    window.invoke_settings_clicked();
    move_to(370.0);
    window
        .window()
        .dispatch_event(WindowEvent::PointerReleased {
            position: position(370.0),
            button,
        });
    assert_eq!(gain(), lowered);
    window.invoke_settings_closed();
    view.frame();
    view.click(x, 394.0);
    assert_eq!(gain(), raised);
    view.key("\u{f700}");
    assert_eq!(gain(), raised + 1.0);
}

#[test]
fn first_listen_tabs_stay_on_the_two_choices_and_escape_declines() {
    let view = View::new(1040, 568);
    view.window.set_first_listen_hint(true);
    view.frame();
    for _ in 0..5 {
        view.key("\t");
        assert!(!view.window.get_power_focused());
        assert!(!view.window.get_preset_selector_focused());
        assert!(!view.window.get_output_selector_focused());
        assert!(!view.window.get_settings_focus_visible());
    }
    view.key("\u{1b}");
    assert!(!view.window.get_first_listen_hint());
    let ui = view.binding.borrow();
    assert!(ui.first_listen_hinted());
    assert!(!ui.state().output().routed);
    assert!(ui.power());
}

#[test]
fn enable_effects_on_first_listen_honors_the_button_when_power_was_off() {
    let view = View::new(1040, 568);
    view.window.invoke_power_toggled();
    view.window.set_first_listen_hint(true);
    view.frame();
    view.key("\n");
    let ui = view.binding.borrow();
    assert!(ui.power());
    assert!(ui.state().output().routed);
    assert!(!view.window.get_first_listen_hint());
}

#[test]
fn custom_hex_can_be_edited_by_keyboard_and_returns_to_settings_tab_order() {
    let view = View::new(1040, 568);
    view.window.invoke_settings_clicked();
    view.frame();
    for _ in 0..4 {
        view.key("\t");
    }
    view.key("\n");
    assert!(view.binding.borrow().custom_accent());
    view.key("\t");
    for digit in ["#", "2", "3", "4", "5", "6", "7"] {
        view.key(digit);
    }
    assert_eq!(view.binding.borrow().custom_hex(), "#234567");
    view.key("\t");
    assert_eq!(view.window.get_focus_report(), "settings:11");
    view.key("\u{19}");
    view.key("\u{1b}");
    assert!(!view.binding.borrow().settings_open());
}

#[test]
fn hotplug_preserves_keyboard_target_by_device_and_port() {
    let view = View::new(1040, 568);
    let mut outputs = view.binding.borrow().output_rows().to_vec();
    outputs.insert(
        2,
        MenuRow::output("Speaker", "", "builtin", "speaker", true),
    );
    outputs.insert(
        3,
        MenuRow::output("Jack", "", "builtin", "headphones", true),
    );
    view.binding
        .borrow_mut()
        .refresh_outputs(outputs.clone(), None);
    view.binding.borrow_mut().restore_output("", "", true);
    view.window.invoke_output_toggle();
    view.frame();
    view.key("\u{f701}");
    view.key("\u{f701}");
    outputs.insert(2, MenuRow::output("USB", "", "usb", "", true));
    view.binding.borrow_mut().refresh_outputs(outputs, None);
    view.binding.borrow().sync(&view.window);
    view.frame();
    view.key("\n");
    let ui = view.binding.borrow();
    assert_eq!(ui.state().output().preferred_name, "builtin");
    assert_eq!(ui.state().output().preferred_port, "headphones");
}

#[test]
fn compact_screen_renders_toast_inside_visible_area() {
    let view = View::new(500, 360);
    let before = view.frame();
    view.binding
        .borrow_mut()
        .show_toast("Unable to load this preset");
    view.binding.borrow().sync(&view.window);
    let after = view.frame();
    let changed = (270..340)
        .flat_map(|y| (40..440).map(move |x| y * 500 + x))
        .filter(|&i| before[i] != after[i])
        .count();
    assert!(changed > 150, "visible toast changed only {changed} pixels");
}

#[test]
fn boot_actions_support_keyboard_without_activating_the_mixer() {
    let view = View::new(500, 360);
    let retries = Rc::new(Cell::new(0));
    let quits = Rc::new(Cell::new(0));
    let count = retries.clone();
    view.window
        .on_boot_retry_clicked(move || count.set(count.get() + 1));
    let count = quits.clone();
    view.window
        .on_boot_quit_clicked(move || count.set(count.get() + 1));
    view.window.set_boot_failed(true);
    view.frame();
    view.key("\n");
    assert_eq!(retries.get(), 1);
    view.key("\t");
    view.key(" ");
    assert_eq!(quits.get(), 1);
    assert!(view.binding.borrow().power());
}

#[test]
fn minimize_sets_the_slint_window_state_for_non_winit_visibility_checks() {
    let view = View::new(1040, 568);
    view.window.invoke_minimize_clicked();
    assert!(view.window.window().is_minimized());
}

#[test]
fn unplugging_the_highlighted_device_cannot_activate_its_neighbor() {
    let view = View::new(1040, 568);
    view.binding.borrow_mut().restore_output("", "", true);
    view.window.invoke_output_toggle();
    view.frame();
    view.key("\u{f701}");
    let mut outputs = view.binding.borrow().output_rows().to_vec();
    outputs.remove(2);
    view.binding.borrow_mut().refresh_outputs(outputs, None);
    view.binding.borrow().sync(&view.window);
    view.frame();
    view.key("\n");
    assert_eq!(view.binding.borrow().output_name(), "Automatic");
}

#[test]
fn tab_dismisses_a_menu_before_returning_to_the_mixer() {
    let view = View::new(1040, 568);
    view.window.invoke_output_toggle();
    view.frame();
    view.key("\t");
    assert!(!view.binding.borrow().output_menu_open());
    assert!(view.window.get_output_selector_focused());
}

#[test]
fn large_library_selection_reuses_menu_rows_and_offsets_until_a_rescan() {
    let view = View::new(1040, 568);
    let window = &view.window;
    let mut fixtures = vec![PresetFixture::flat("Default", true)];
    for i in 0..2048 {
        let mut preset = PresetFixture::flat(&format!("Room {i}"), false);
        preset.path = format!("/custom/{i}.fac");
        fixtures.push(preset);
    }
    view.binding
        .borrow_mut()
        .install_catalog(fixtures.clone(), vec![], vec![], 0);
    view.binding.borrow().sync(window);
    let entries = window.get_preset_entries();
    let offsets = window.get_preset_entry_offsets();
    let last = entries.row_count() - 2;
    assert_eq!(last, 2050);
    assert_eq!(offsets.row_data(3), Some(79.0));
    assert_eq!(offsets.row_data(last), Some(79.0 + 2047.0 * 33.0));
    assert_eq!(window.get_preset_last_enabled(), last as i32 + 1);
    assert!(entries.row_data(1).unwrap().selected);

    window.invoke_preset_chosen(last as i32);
    assert_eq!(entries, window.get_preset_entries());
    assert_eq!(offsets, window.get_preset_entry_offsets());
    assert!(!entries.row_data(1).unwrap().selected);
    assert!(entries.row_data(last).unwrap().selected);
    assert_eq!(window.get_preset_initial_highlight(), last as i32);

    // Identity and length can stay fixed when an imported file is renamed.
    fixtures.last_mut().unwrap().label = "Renamed".into();
    view.binding.borrow_mut().install_presets(fixtures);
    view.binding.borrow().sync(window);
    let refreshed = window.get_preset_entries().row_data(last).unwrap();
    assert_eq!(refreshed.label, "Renamed");
    assert!(refreshed.selected);
}

#[test]
fn hiding_dismisses_dropdowns_and_releases_their_rows_without_another_frame() {
    let view = View::new(1040, 568);
    let window = &view.window;
    window.invoke_preset_toggle();
    view.frame();
    let presets = window.get_preset_entries();
    let count = presets.row_count();
    assert!(count > 0);
    UiBinding::prepare_to_hide(window);
    window.hide().unwrap();
    assert!(!view.binding.borrow().preset_menu_open());
    assert_eq!(presets.row_count(), 0);

    window.show().unwrap();
    view.binding.borrow().sync(window);
    assert_eq!(window.get_preset_entries().row_count(), count);
    assert!(window.get_preset_entries().row_data(1).unwrap().selected);
    window.invoke_output_toggle();
    view.frame();
    let outputs = window.get_output_entries();
    let count = outputs.row_count();
    assert!(count > 0);
    window.invoke_close_clicked();
    assert!(!view.binding.borrow().output_menu_open());
    assert_eq!(outputs.row_count(), 0);
    window.show().unwrap();
    view.binding.borrow().sync(window);
    assert_eq!(window.get_output_entries().row_count(), count);
}

#[test]
fn a_replacement_window_gets_the_saved_menu_models_on_its_first_sync() {
    let view = View::new(1040, 568);
    let presets = view.window.get_preset_entries().row_count();
    let outputs = view.window.get_output_entries().row_count();
    assert!(presets > 0 && outputs > 0);
    view.window.hide().unwrap();
    drop(view.window);
    let replacement = AppWindow::new().unwrap();
    UiBinding::attach(&replacement, view.binding);
    assert_eq!(replacement.get_output_entries().row_count(), outputs);
    assert_eq!(replacement.get_preset_entries().row_count(), presets);
}

#[test]
fn boot_wait_to_failure_exposes_retry_without_leaking_focus() {
    let view = View::new(500, 360);
    let retries = Rc::new(Cell::new(0));
    let quits = Rc::new(Cell::new(0));
    let count = retries.clone();
    view.window
        .on_boot_retry_clicked(move || count.set(count.get() + 1));
    let count = quits.clone();
    view.window
        .on_boot_quit_clicked(move || count.set(count.get() + 1));
    view.window.set_boot_waiting(true);
    view.frame();
    view.key("\t");
    view.key("\n");
    assert_eq!(quits.get(), 1);
    view.window.set_boot_waiting(false);
    view.window.set_boot_failed(true);
    view.frame();
    view.key("\n");
    assert_eq!(retries.get(), 1);
    assert_eq!(quits.get(), 1);
    view.window.set_boot_waiting(true);
    view.window.set_boot_failed(false);
    view.frame();
    view.key(" ");
    assert_eq!(quits.get(), 2);
    assert!(view.binding.borrow().power());
}

#[test]
fn save_reopening_replaces_cancelled_text_with_the_current_suggestion() {
    let view = View::new(1040, 568);
    view.window.invoke_save_opened();
    view.frame();
    let suggestion = view.binding.borrow().save_suggestion();
    view.key("Q");
    assert!(view.binding.borrow().save_name().contains('Q'));
    view.key("\u{1b}");
    view.frame();
    view.window.invoke_save_opened();
    view.frame();
    assert_eq!(view.binding.borrow().save_name(), suggestion);
    view.key("X");
    assert!(!view.binding.borrow().save_name().contains('Q'));
}

#[test]
fn first_listen_actions_fit_in_the_visible_compact_viewport() {
    let view = View::new(500, 360);
    view.window.set_first_listen_hint(true);
    view.frame();
    view.click(240.0, 20.0);
    assert!(
        !view.window.get_first_listen_hint(),
        "top of the compact screen should be backdrop"
    );
}

#[test]
fn closing_save_from_the_preset_menu_restores_its_keyboard_opener() {
    let view = View::new(1040, 568);
    view.window.invoke_preset_toggle();
    view.frame();
    view.key("\u{f72b}");
    view.key("\n");
    view.frame();
    assert!(view.binding.borrow().save_open());
    view.key("\u{1b}");
    view.frame();
    view.key("\n");
    assert!(view.binding.borrow().preset_menu_open());
}

#[test]
fn committing_a_choice_returns_keyboard_input_to_its_selector() {
    let view = View::new(1040, 568);
    view.window.invoke_output_toggle();
    view.frame();
    view.key("\u{f72b}");
    view.key("\n");
    view.frame();
    assert!(!view.binding.borrow().output_menu_open());
    view.key("\n");
    assert!(view.binding.borrow().output_menu_open());
    view.key("\u{1b}");
    view.window.invoke_preset_toggle();
    view.frame();
    view.key("\u{f701}");
    view.key("\n");
    view.frame();
    assert!(!view.binding.borrow().preset_menu_open());
    view.key("\n");
    assert!(view.binding.borrow().preset_menu_open());
}

#[test]
fn confirming_save_from_settings_restores_the_settings_opener() {
    let view = View::new(1040, 568);
    view.window.invoke_settings_clicked();
    view.frame();
    view.window.invoke_save_opened();
    view.frame();
    view.key("\n");
    view.frame();
    assert!(!view.binding.borrow().settings_open());
    assert!(!view.binding.borrow().save_open());
    view.key("\n");
    assert!(view.binding.borrow().settings_open());
}

#[test]
fn end_scrolls_the_preset_menu_to_a_clickable_save_row() {
    let view = View::new(1040, 568);
    view.window.invoke_preset_toggle();
    view.frame();
    view.key("\u{f72b}");
    view.frame();
    view.click(118.0, 440.0);
    assert!(view.binding.borrow().save_open());
}

#[test]
fn reopening_the_menu_reveals_a_selected_preset_near_the_end() {
    let view = View::new(1040, 568);
    view.window.invoke_preset_toggle();
    view.frame();
    view.key("\u{f72b}");
    view.key("\u{f700}");
    view.key("\n");
    view.frame();
    let selection = view.binding.borrow().preset_name().to_owned();
    view.key("\n");
    view.frame();
    view.click(118.0, 440.0);
    assert_eq!(view.binding.borrow().preset_name(), selection);
    assert!(!view.binding.borrow().preset_menu_open());
}

#[test]
fn compact_pan_does_not_strand_the_first_listen_keyboard() {
    let view = View::new(500, 360);
    view.window.set_first_listen_hint(true);
    view.frame();
    view.click(310.0, 350.0);
    view.frame();
    view.key("\u{1b}");
    assert!(!view.window.get_first_listen_hint());
}

#[test]
fn compact_pan_keeps_escape_on_the_innermost_layer() {
    let view = View::new(500, 360);
    view.window.invoke_settings_clicked();
    view.frame();
    view.window.invoke_save_opened();
    view.frame();
    view.click(180.0, 350.0);
    view.frame();
    view.key("\u{1b}");
    assert!(!view.binding.borrow().save_open());
    assert!(view.binding.borrow().settings_open());
    view.click(490.0, 190.0);
    view.frame();
    view.key("\u{1b}");
    assert!(!view.binding.borrow().settings_open());
    view.window.invoke_preset_toggle();
    view.frame();
    view.click(220.0, 350.0);
    view.frame();
    view.key("\u{1b}");
    assert!(!view.binding.borrow().preset_menu_open());
}

#[test]
fn compact_pan_preserves_the_decline_choice_on_first_listen() {
    let view = View::new(500, 360);
    view.window.set_first_listen_hint(true);
    view.frame();
    view.key("\t");
    view.click(310.0, 350.0);
    view.frame();
    view.key("\n");
    assert!(!view.window.get_first_listen_hint());
    assert!(!view.binding.borrow().state().output().routed);
}

#[test]
fn compact_preset_menu_reveals_save_above_the_pan_bar() {
    let view = View::new(500, 360);
    view.window.invoke_preset_toggle();
    view.frame();
    view.key("\u{f72b}");
    view.frame();
    view.click(110.0, 316.0);
    assert!(view.binding.borrow().save_open());
}

#[test]
fn compact_output_menu_stays_inside_the_visible_screen() {
    let view = View::new(500, 360);
    view.window.invoke_output_toggle();
    view.frame();
    view.click(110.0, 173.0);
    assert!(view.binding.borrow().state().output().routed);
    assert!(!view.binding.borrow().output_menu_open());
}

#[test]
fn compositor_resize_leaves_the_whole_header_reachable() {
    let view = View::new(1040, 568);
    view.frame();
    view.screen.set_size(PhysicalSize::new(960, 568));
    view.frame();
    view.click(928.0, 558.0);
    view.frame();
    view.click(868.0, 26.0);
    assert!(view.binding.borrow().settings_open());
}

#[test]
fn resizing_an_already_panned_window_cannot_strand_the_controls() {
    let view = View::new(500, 360);
    view.frame();
    view.click(468.0, 350.0);
    view.frame();
    view.screen.set_size(PhysicalSize::new(960, 568));
    view.window.set_screen_width(960.0);
    view.window.set_screen_height(568.0);
    view.frame();
    view.click(868.0, 26.0);
    assert!(view.binding.borrow().settings_open());
}

#[test]
fn compact_wheel_and_touchpad_reach_both_axes_without_the_pan_bars() {
    let view = View::new(500, 360);
    view.frame();
    view.scroll(0.0, -228.0);
    view.click(190.0, 266.0);
    assert_eq!(view.binding.borrow().effects()[4], 5.0);
    view.scroll(-560.0, 228.0);
    view.click(388.0, 26.0);
    assert!(view.binding.borrow().settings_open());
    view.key("\u{1b}");
    view.window
        .window()
        .dispatch_event(WindowEvent::KeyPressed {
            text: slint::platform::Key::Shift.into(),
        });
    view.scroll(0.0, 560.0);
    view.window
        .window()
        .dispatch_event(WindowEvent::KeyReleased {
            text: slint::platform::Key::Shift.into(),
        });
    view.click(190.0, 105.0);
    assert!(view.binding.borrow().preset_menu_open());
}

#[test]
fn wheel_pans_horizontally_when_that_is_the_only_hidden_axis() {
    let view = View::new(960, 568);
    view.frame();
    view.scroll(0.0, -100.0);
    view.click(868.0, 26.0);
    assert!(view.binding.borrow().settings_open());
}
