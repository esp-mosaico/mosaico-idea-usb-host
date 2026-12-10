idf_component_register(
    SRCS "app_store.c"
    INCLUDE_DIRS "include"
    REQUIRES app_types esp_common
    PRIV_REQUIRES esp-mosaico-bsp esp_driver_spi esp_driver_gpio spi_nand_flash
                  joltwallet__littlefs esp_blockdev esp_timer freertos log heap)
