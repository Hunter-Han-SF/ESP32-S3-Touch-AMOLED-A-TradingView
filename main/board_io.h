#pragma once

#include "driver/i2c_master.h"

/* All three devices share the already initialized CST9220 bus. */
static inline esp_err_t board_attach(i2c_master_bus_handle_t bus, uint8_t address,
                                     i2c_master_dev_handle_t *dev)
{
    if (!bus) return ESP_ERR_INVALID_STATE;
    esp_err_t err = i2c_master_probe(bus, address, 20);
    if (err != ESP_OK) return err;
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = address, .scl_speed_hz = 400000,
    };
    return i2c_master_bus_add_device(bus, &cfg, dev);
}

static inline esp_err_t board_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, out, len, 20);
}

static inline esp_err_t board_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    const uint8_t cmd[] = {reg, value};
    return i2c_master_transmit(dev, cmd, sizeof(cmd), 20);
}

void board_rtc_seed(i2c_master_dev_handle_t rtc);
void board_rtc_poll(i2c_master_dev_handle_t rtc, uint32_t now_ms);
