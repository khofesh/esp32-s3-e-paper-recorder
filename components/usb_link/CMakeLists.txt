idf_component_register(
    SRCS "usb_link.cpp"
    PRIV_REQUIRES main esp_app_format
    REQUIRES esp_driver_usb_serial_jtag app_state
    INCLUDE_DIRS "./")
