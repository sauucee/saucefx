use slint::platform::software_renderer::{MinimalSoftwareWindow, RepaintBufferType};
use slint::platform::{Platform, PlatformError, WindowAdapter};
use std::rc::Rc;

struct Offscreen;

impl Platform for Offscreen {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, PlatformError> {
        // A test can bind several windows at once. Each needs its own event
        // state and the same initial dimensions as the desktop view.
        let window = MinimalSoftwareWindow::new(RepaintBufferType::NewBuffer);
        window.set_size(slint::PhysicalSize::new(1040, 568));
        Ok(window)
    }
}

pub fn use_offscreen_if_headless() {
    // Exercise winit under Xvfb and on desktops. A configured display or
    // backend that fails to initialize should still fail the test.
    if cfg!(target_os = "linux")
        && [
            "DISPLAY",
            "WAYLAND_DISPLAY",
            "WAYLAND_SOCKET",
            "SLINT_BACKEND",
        ]
        .iter()
        .all(|name| std::env::var_os(name).is_none())
    {
        slint::platform::set_platform(Box::new(Offscreen)).unwrap();
    }
}
