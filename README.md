# PaperColor User Demo

### SKU: C151 / C164 (PaperColor Max)

## Supported Hardware

The same firmware supports both models and detects the board automatically at boot (unknown boards halt with a diagnostic instead of falling back):

- **C151**: original PaperColor behavior and UI defaults.
- **C164 / PaperColor Max**: 1200×1600 portrait by default (rotatable to 1600×1200), AHT20 temperature/humidity sensor, native 1-bit SDMMC storage, MAX power/charging/RTC wake handling, and `PaperColorMax-XXXXXX` AP name.

## Related Link

- [C151 Document & Datasheet](https://docs.m5stack.com/en/products/sku/C151).
- [C164 Document & Datasheet](https://docs.m5stack.com/en/products/sku/C164).

## Dependencies

- M5GFX `0.3.3` submodule pinned at `0ef95eeccf50cfc4bd477419a4617abc14f049f0` for PV61522 dithering support.
- M5Unified `0.3.3` submodule pinned at `161dff312b44daf9ffc53d2522c5a26a935c63fd`.
- M5PM1 component `^1.0.7`.

## IDF Build

#### Tool Chains

[ESP-IDF v5.5.7](https://docs.espressif.com/projects/esp-idf/en/v5.5.7/esp32s3/index.html)

#### Clone Submodules


```bash
git submodule update --init --recursive
```

#### Build

```bash
idf.py build
```

#### Flash

```bash
idf.py flash
```

## Acknowledgments

This project references the following open-source libraries and resources:

- https://github.com/m5stack/M5GFX
- https://github.com/m5stack/M5Unified
- https://github.com/m5stack/M5PM1
- https://components.espressif.com/components?q=esp_tinyusb
- https://components.espressif.com/components/espressif/qrcode
- https://components.espressif.com/components/espressif/mdns

## License


- [MIT](LICENSE)