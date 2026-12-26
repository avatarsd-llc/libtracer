# integrations — Platform and framework wrappers

Each subfolder packages the libtracer reference implementation for a specific platform or framework. They are thin: they configure build files, register the library with the host's package format, and provide a minimal example.

The ESP-IDF component, the PlatformIO package and the ESPHome component are the esp-idf
platform's, in [`cpp/platform/esp-idf/`](../platform/esp-idf/) (#3256), which owns their manifests
and publishes them.

## Bridges

A *bridge* is an integration that translates a foreign protocol (Modbus, Z-Wave, vendor-X RPC, …) into libtracer. Bridges may live in-tree under `cpp/integrations/bridges/<protocol>/` or out-of-tree as separate repos. See [CONTRIBUTING.md](../../.github/CONTRIBUTING.md#bridges-smart-device-adapters-for-incompatible-protocols).
