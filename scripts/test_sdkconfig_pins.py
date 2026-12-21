#!/usr/bin/env python3
"""Pin checks for the display/touch SPI configs in configs/.

Several boards share one SPI bus between the display and the touch controller.
lvgl_spi_conf.h only recognizes that shared bus when the touch MOSI/CLK match
the display's; otherwise lvgl_helpers.c initializes the same SPI host twice,
spi_bus_initialize() fails with ESP_ERR_INVALID_STATE, the error is ignored,
and the touch device is attached to the display bus instead. Touch then samples
whatever MISO line the display bus routed (on the Phantom: the ILI9341 MOSI
pin), which reads back as a constant press in the screen corner.

The pin numbers themselves are hardware facts from the board vendor and cannot
be derived here. These tests only reject configs that are internally
inconsistent.

run:  python scripts/test_sdkconfig_pins.py
      python -m pytest scripts/test_sdkconfig_pins.py
"""

import pathlib
import re
import unittest

REPO = pathlib.Path(__file__).resolve().parent.parent
CONFIGS = REPO / "configs"


def read_config(path):
    """Parse a sdkconfig into {key: value}; 'is not set' lines stay out."""
    values = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        key, _, value = line.partition("=")
        values[key] = value
    return values


def pin(cfg, key):
    value = cfg.get(key)
    return int(value) if value is not None and re.fullmatch(r"\d+", value) else None


class TestTouchPins(unittest.TestCase):
    def xpt2046_configs(self):
        for path in sorted(CONFIGS.glob("sdkconfig.*")):
            cfg = read_config(path)
            if cfg.get("CONFIG_LV_TOUCH_CONTROLLER_XPT2046") == "y":
                yield path, cfg

    def test_touch_miso_is_not_the_display_mosi_pin(self):
        """One GPIO cannot be master-out for the display and master-in for touch."""
        offenders = []
        for path, cfg in self.xpt2046_configs():
            miso = pin(cfg, "CONFIG_LV_TOUCH_SPI_MISO")
            mosi = pin(cfg, "CONFIG_LV_DISP_SPI_MOSI")
            if miso is not None and miso == mosi:
                offenders.append(
                    f"{path.name}: touch MISO {miso} is the display MOSI pin")
        self.assertEqual(
            offenders, [],
            "touch is wired to the display's MOSI line, so its reads echo the "
            "command it just sent instead of the touch controller's output: "
            + "; ".join(offenders))

    def test_shared_clock_implies_shared_bus_pins(self):
        """Touch that reuses the display clock must declare the same bus pins.

        lvgl_spi_conf.h sets SHARED_SPI_BUS from TP_SPI_MOSI == DISP_SPI_MOSI
        and TP_SPI_CLK == DISP_SPI_CLK; a matching clock with a different MOSI
        silently takes the double-initialization path above.
        """
        offenders = []
        for path, cfg in self.xpt2046_configs():
            touch_clk = pin(cfg, "CONFIG_LV_TOUCH_SPI_CLK")
            disp_clk = pin(cfg, "CONFIG_LV_DISP_SPI_CLK")
            if touch_clk is None or touch_clk != disp_clk:
                continue
            touch_mosi = pin(cfg, "CONFIG_LV_TOUCH_SPI_MOSI")
            disp_mosi = pin(cfg, "CONFIG_LV_DISP_SPI_MOSI")
            if touch_mosi != disp_mosi:
                offenders.append(
                    f"{path.name}: touch MOSI {touch_mosi} != display MOSI {disp_mosi}")
            if cfg.get("CONFIG_LV_DISPLAY_USE_SPI_MISO") == "y":
                touch_miso = pin(cfg, "CONFIG_LV_TOUCH_SPI_MISO")
                disp_miso = pin(cfg, "CONFIG_LV_DISP_SPI_MISO")
                if touch_miso != disp_miso:
                    offenders.append(
                        f"{path.name}: touch MISO {touch_miso} != display MISO {disp_miso}")
        self.assertEqual(
            offenders, [],
            "touch and display share the SPI clock, so they must share the "
            "data pins too: " + "; ".join(offenders))


if __name__ == "__main__":
    unittest.main()
