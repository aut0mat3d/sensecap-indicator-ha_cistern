/*!
 * \file      sx126x-board.h
 *
 * \brief     Target board SX126x driver implementation
 *
 * \copyright Revised BSD License, see section \ref LICENSE.
 *
 * \code
 *                ______                              _
 *               / _____)             _              | |
 *              ( (____  _____ ____ _| |_ _____  ____| |__
 *               \____ \| ___ |    (_   _) ___ |/ ___)  _ \
 *               _____) ) ____| | | || |_| ____( (___| | | |
 *              (______/|_____)_|_|_| \__)_____)\____)_| |_|
 *              (C)2013-2017 Semtech
 *
 * \endcode
 *
 * \author    Miguel Luis ( Semtech )
 *
 * \author    Gregory Cristian ( Semtech )
 */
#ifndef __SX126x_BOARD_H__
#define __SX126x_BOARD_H__

#ifdef __cplusplus
extern "C"
{
#endif

#include <stdint.h>
#include <stdbool.h>
#include "sx126x.h"

/*!
 * \brief Initializes the radio I/Os pins interface
 */
void SX126xIoInit( void );

/*!
 * \brief Initializes DIO IRQ handlers
 *
 * \param [IN] irqHandlers Array containing the IRQ callback functions
 */
void SX126xIoIrqInit( DioIrqHandler dioIrq );

/*!
 * \brief De-initializes the radio I/Os pins interface.
 *
 * \remark Useful when going in MCU low power modes
 */
void SX126xIoDeInit( void );

/*!
 * \brief Initializes the TCXO power pin.
 */
void SX126xIoTcxoInit( void );

/*!
 * \brief Initializes RF switch control pins.
 */
void SX126xIoRfSwitchInit( void );

/*!
 * \brief Initializes the radio debug pins.
 */
void SX126xIoDbgInit( void );

/*!
 * \brief HW Reset of the radio
 */
void SX126xReset( void );

/*!
 * \brief Blocking loop to wait while the Busy pin in high
 */
void SX126xWaitOnBusy( void );

/*!
 * \brief Wakes up the radio
 */
void SX126xWakeup( void );

/*!
 * \brief Send a command that write data to the radio
 *
 * \param [in]  opcode        Opcode of the command
 * \param [in]  buffer        Buffer to be send to the radio
 * \param [in]  size          Size of the buffer to send
 */
void SX126xWriteCommand( RadioCommands_t opcode, uint8_t *buffer, uint16_t size );

/*!
 * \brief Send a command that read data from the radio
 *
 * \param [in]  opcode        Opcode of the command
 * \param [out] buffer        Buffer holding data from the radio
 * \param [in]  size          Size of the buffer
 *
 * \retval status Return command radio status
 */
uint8_t SX126xReadCommand( RadioCommands_t opcode, uint8_t *buffer, uint16_t size );

/*!
 * \brief Write a single byte of data to the radio memory
 *
 * \param [in]  address       The address of the first byte to write in the radio
 * \param [in]  value         The data to be written in radio's memory
 */
void SX126xWriteRegister( uint16_t address, uint8_t value );

/*!
 * \brief Read a single byte of data from the radio memory
 *
 * \param [in]  address       The address of the first byte to write in the radio
 *
 * \retval      value         The value of the byte at the given address in radio's memory
 */
uint8_t SX126xReadRegister( uint16_t address );

/*!
 * \brief Sets the radio output power.
 *
 * \param [IN] power Sets the RF output power
 */
void SX126xSetRfTxPower( int8_t power );

/*!
 * \brief Gets the device ID
 *
 * \retval id Connected device ID
 */
uint8_t SX126xGetDeviceId( void );

/*!
 * \brief Initializes the RF Switch I/Os pins interface
 */
void SX126xAntSwOn( void );

/*!
 * \brief De-initializes the RF Switch I/Os pins interface
 *
 * \remark Needed to decrease the power consumption in MCU low power modes
 */
void SX126xAntSwOff( void );

/*!
 * \brief Checks if the given RF frequency is supported by the hardware
 *
 * \param [IN] frequency RF frequency to be checked
 * \retval isSupported [true: supported, false: unsupported]
 */
bool SX126xCheckRfFrequency( uint32_t frequency );

/*!
 * \brief Gets the Defines the time required for the TCXO to wakeup [ms].
 *
 * \retval time Board TCXO wakeup time in ms.
 */
uint32_t SX126xGetBoardTcxoWakeupTime( void );

/*!
 * \brief Gets current state of DIO1 pin state.
 *
 * \retval state DIO1 pin current state.
 */
uint32_t SX126xGetDio1PinState( void );

/*!
 * \brief [CISTERN PATCH] Diagnostics of the IO expander path: failed NSS writes, failed BUSY
 *        reads (both cumulative since boot) and the longest BUSY wait in microseconds.
 *
 * \param [IN] reset_max  true: restart the BUSY maximum after reading it
 */
void SX126xBoardGetDiag( uint32_t *nss_err, uint32_t *busy_read_err, uint32_t *busy_max_us, bool reset_max );

/* [CISTERN PATCH] SX1262 reference clock of the board.
 * SenseCAP Indicator boards exist with a 32 MHz crystal and with a TCXO supplied by DIO3. On TCXO
 * boards the PCA9535 pin IO11 (IO1_3) has a pull-up (Seeed upstream SenseCAP_Indicator_ESP32,
 * commits 55d1df47 / 38854d0a, 2025-01). Override for other hardware, e.g. in CMake:
 *   target_compile_definitions(${COMPONENT_LIB} PRIVATE SX126X_BOARD_CLOCK=SX126X_BOARD_CLOCK_XTAL)
 * Wrong settings: TCXO mode on a crystal board drives the crystal out of spec, crystal mode on a
 * TCXO board leaves the TCXO unpowered (no reception at all). */
#define SX126X_BOARD_CLOCK_AUTO   0   /* detect with SX126X_BOARD_CLOCK_DETECT_PIN at start-up */
#define SX126X_BOARD_CLOCK_XTAL   1
#define SX126X_BOARD_CLOCK_TCXO   2
#ifndef SX126X_BOARD_CLOCK
#define SX126X_BOARD_CLOCK            SX126X_BOARD_CLOCK_AUTO
#endif
#ifndef SX126X_BOARD_CLOCK_DETECT_PIN
#define SX126X_BOARD_CLOCK_DETECT_PIN 11              /* IO expander pin, high = TCXO */
#endif
#ifndef SX126X_BOARD_TCXO_VOLTAGE
#define SX126X_BOARD_TCXO_VOLTAGE     TCXO_CTRL_2_4V  /* DIO3 supply of the TCXO */
#endif
#ifndef SX126X_BOARD_TCXO_WAKEUP_MS
#define SX126X_BOARD_TCXO_WAKEUP_MS   5
#endif
#ifndef SX126X_BOARD_XTAL_TRIM
#define SX126X_BOARD_XTAL_TRIM        16              /* XTA / XTB load caps, hw 1.3 or above (older: 25) */
#endif

/*!
 * \brief [CISTERN PATCH] Clock source in use (decided in SX126xIoInit).
 *
 * \retval true: TCXO controlled by DIO3, false: crystal
 */
bool SX126xBoardHasTcxo( void );

/*!
 * \brief Gets the current Radio OperationMode variable
 *
 * \retval      RadioOperatingModes_t last operating mode
 */
RadioOperatingModes_t SX126xGetOperatingMode( void );

/*!
 * \brief Sets/Updates the current Radio OperationMode variable.
 *
 * \remark WARNING: This function is only required to reflect the current radio
 *                  operating mode when processing interrupts.
 *
 * \param [in] mode           New operating mode
 */
void SX126xSetOperatingMode( RadioOperatingModes_t mode );

/*!
 * Radio hardware and global parameters
 */
extern SX126x_t SX126x;

void bsp_sx126x_init(void);

#ifdef __cplusplus
}
#endif

#endif // __SX126x_BOARD_H__
