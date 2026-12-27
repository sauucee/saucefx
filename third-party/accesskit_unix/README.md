# AccessKit Unix adapter

This is the Unix adapter for [AccessKit](https://accesskit.dev/). It exposes an AccessKit accessibility tree through the AT-SPI protocol.

## SauceFX patch

Based on the published `0.24.2` crate from upstream commit
`6d0a5fef47a2b4a4395b8689eb6db9d35874f7f8`. Its original archive has SHA-256
`f3306042385f495780540ed0689c8caf3b976b13a6caccda93be9b745417060e`.

`src/context.rs` tracks the interfaces exported for each live window on the
accessibility bus thread. When a window is destroyed, it marks those objects
defunct, removes them from the AT-SPI cache, and unregisters them. Node paths
in `src/atspi/object_id.rs` use a single leaf so zbus can reclaim the entire
path. The application root and other windows stay available.

Recheck `packaging/native/appimage/test-accessibility.sh` before removing this
patch or updating AccessKit. The test checks both the exported paths after
closing a window and the accessible controls after opening it again.

## Compatibility with async runtimes

While this crate's API is purely blocking, it internally spawns asynchronous tasks on an executor.

- If you use tokio, make sure to enable the `tokio` feature of this crate.
- If you use another async runtime or if you don't use one at all, the default feature will suit your needs.
