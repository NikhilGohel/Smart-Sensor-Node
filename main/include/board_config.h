#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H

/*
 * ESP32C6XBEE Hardware Pin Allocation (Fixed — do not modify)
 * Module: ESP32-C6-WROOM-1U-N4 (4 MB flash, 512 KB SRAM, U.FL antenna)
 * Footprint: 2x10 header at 2.0 mm pitch (XBee form factor)
 *
 * UART0 (GPIO16/GPIO17) is reserved for programming and console logging.
 * UART1 (GPIO10/GPIO11) connects to the panel controller via J2-10 / J2-9.
 */

#define BOARD_MODBUS_UART_NUM       1
#define BOARD_MODBUS_TX_GPIO        10  /* J2-10 */
#define BOARD_MODBUS_RX_GPIO        11  /* J2-9  */
#define BOARD_MODBUS_UART_BUF_SIZE  256

#define BOARD_CONSOLE_TX_GPIO       16  /* J1-2 (UART0, kept free) */
#define BOARD_CONSOLE_RX_GPIO       17  /* J1-3 (UART0, kept free) */

#define BOARD_STATUS_LED_GPIO       15  /* D1 on module (active low) */
#define BOARD_USER_SW_GPIO          20  /* SW1 on module (active low) */
#define BOARD_BOOT_STRAP_GPIO       9   /* J3-2 */

#endif /* BOARD_CONFIG_H */
