# Local package example

From the repository root with Agni installed and `bin` on PATH:

~~~text
agni fetch --manifest-path examples/packages/vortex-packer/agni.toml --offline
agni check --manifest-path examples/packages/vortex-packer/agni.toml --offline --locked
agni run --manifest-path examples/packages/vortex-packer/agni.toml --offline --locked
agni test --manifest-path examples/packages/vortex-packer/agni.toml --offline --locked --release
~~~

The first command prepares or validates the local graph lock. Subsequent commands freeze its selections. The application and test return zero after calling a function from the separate package `vortex-common` through the explicit import alias `vortex_common`. All sources are local and no C interoperability is implied.
