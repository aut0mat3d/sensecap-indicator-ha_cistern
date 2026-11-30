#include <stdlib.h>
#include "radio.h"
#include "sx126x-board.h"
#include "driver/i2c.h"
#include <string.h>

#include "bsp_i2c.h"
#include "esp_timer.h"
#include "tca9535.h"   /* [CISTERN PATCH] 16 bit input read for the clock detection pin */

//#define SX126X_SPI_DBUG 

#define EXPANDER_IO_RADIO_NSS                                   0
#define EXPANDER_IO_RADIO_RST                                   1
#define EXPANDER_IO_RADIO_BUSY                                  2
#define EXPANDER_IO_RADIO_DIO_1                                 3

#define HOST_ID                 SPI3_HOST
// #define ESP32_RADIO_MOSI        GPIO_NUM_48
// #define ESP32_RADIO_MISO        GPIO_NUM_47
// #define ESP32_RADIO_SCLK        GPIO_NUM_41
#define ESP32_EXPANDER_IO_INT   GPIO_NUM_42

#define GPIO_QUEUE_STACK  (10240)

static const int SPI_Frequency = 2000000;
static spi_device_handle_t SpiHandle;
static SemaphoreHandle_t   radio_mutex;


static io_expander_ops_t *p_io_expander = NULL;
static QueueHandle_t gpio_evt_queue = NULL;
static DioIrqHandler * g_dioIrq;

static const char *TAG = "sx126x";

static RadioOperatingModes_t OperatingMode;
static bool init_flag = false;

/* [CISTERN PATCH] Diagnostics of the IO expander path (NSS and BUSY run over the PCA9535 on the
 * I2C bus shared with the touch panel). Counters only, no change of the access sequence:
 * a failed NSS write silently loses / merges an SX1262 command, a failed BUSY read is retried. */
static volatile uint32_t s_diag_nss_err = 0;
static volatile uint32_t s_diag_busy_read_err = 0;
static volatile uint32_t s_diag_busy_max_us = 0;

static inline void nss_set(bool level)
{
    if (p_io_expander->set_level(EXPANDER_IO_RADIO_NSS, level) != ESP_OK) {
        s_diag_nss_err++;
    }
}

void SX126xBoardGetDiag(uint32_t *nss_err, uint32_t *busy_read_err, uint32_t *busy_max_us, bool reset_max)
{
    if (nss_err) *nss_err = s_diag_nss_err;
    if (busy_read_err) *busy_read_err = s_diag_busy_read_err;
    if (busy_max_us) *busy_max_us = s_diag_busy_max_us;
    if (reset_max) s_diag_busy_max_us = 0;
}

static void IRAM_ATTR gpio_isr_handler(void* arg)
{
    uint32_t gpio_num = (uint32_t) arg;
    xQueueSendFromISR(gpio_evt_queue, &gpio_num, NULL);
}

static void expander_io_int(void* arg)
{
    uint32_t io_num;
    for(;;) {
        if(xQueueReceive(gpio_evt_queue, &io_num, portMAX_DELAY)) {
            //printf("GPIO[%"PRIu32"] intr, val: %d\n", io_num, gpio_get_level(io_num));
            if (g_dioIrq) {
                g_dioIrq(0); //handle irq
            }
        }
    }
}

static bool spi_write_byte(uint8_t* data_in, size_t DataLength )
{
#ifdef SX126X_SPI_DBUG
    printf("spi write: ");
    for(int i =0; i < DataLength ; i++) {
        printf("%x ",data_in[i]);
    }
    printf("\r\n");
#endif

	spi_transaction_t SPITransaction;

	if ( DataLength > 0 ) {
		memset( &SPITransaction, 0, sizeof( spi_transaction_t ) );
		SPITransaction.length = DataLength * 8;
		SPITransaction.tx_buffer = data_in;
		SPITransaction.rx_buffer = NULL;
		spi_device_transmit( SpiHandle, &SPITransaction );
	}

	return true;
}

static bool spi_read_byte(uint8_t* data_out, size_t DataLength )
{
	spi_transaction_t SPITransaction;

	if ( DataLength > 0 ) {
		memset( &SPITransaction, 0, sizeof( spi_transaction_t ) );
		SPITransaction.length = DataLength * 8;
		SPITransaction.tx_buffer = NULL;
		SPITransaction.rx_buffer = data_out;
		spi_device_transmit( SpiHandle, &SPITransaction );
	}

#ifdef SX126X_SPI_DBUG
    printf("spi read: ");
    for(int i =0; i < DataLength ; i++) {
        printf("%x ",data_out[i]);
    }
    printf("\r\n");
#endif
	return true;
}

static uint8_t spi_transfer(uint8_t* data_in, uint8_t* data_out, size_t DataLength)
{
	spi_transaction_t SPITransaction;

	if ( DataLength > 0 ) {
		memset( &SPITransaction, 0, sizeof( spi_transaction_t ) );
		SPITransaction.length = DataLength * 8;
		SPITransaction.tx_buffer = data_in;
		SPITransaction.rx_buffer = data_out;
		spi_device_transmit( SpiHandle, &SPITransaction );
	}

#ifdef SX126X_SPI_DBUG
    printf("spi write: ");
    for(int i =0; i < DataLength ; i++) {
        printf("%x ",data_in[i]);
    }
    printf(",read: ");
    for(int i =0; i < DataLength ; i++) {
        printf("%x ",data_out[i]);
    }
    printf("\r\n");
#endif
	return true;
}

/* [CISTERN PATCH] Clock source, see SX126X_BOARD_CLOCK in sx126x-board.h */
static bool s_have_tcxo = false;

bool SX126xBoardHasTcxo( void )
{
    return s_have_tcxo;
}

static void sx126x_board_detect_clock( void )
{
#if SX126X_BOARD_CLOCK == SX126X_BOARD_CLOCK_AUTO
    /* The pin is an output (low) until here: the TCA9535 driver starts with all pins as outputs */
    p_io_expander->set_direction(SX126X_BOARD_CLOCK_DETECT_PIN, 0); //input
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t high_cnt = 0, read_ok = 0;
    for (int i = 0; i < 5; i++) {
        uint16_t pins = 0;   /* 16 bit read: the board ops only return port 0 */
        if (tca9535_read_input_pins(&pins) == ESP_OK) {
            read_ok++;
            if (pins & (1U << SX126X_BOARD_CLOCK_DETECT_PIN)) high_cnt++;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    s_have_tcxo = (high_cnt >= 3);
    ESP_LOGI(TAG, "SX1262 clock: %s (auto: expander IO%u high in %u of %u reads)",
             s_have_tcxo ? "TCXO" : "crystal", (unsigned)SX126X_BOARD_CLOCK_DETECT_PIN,
             (unsigned)high_cnt, (unsigned)read_ok);
#else
    s_have_tcxo = (SX126X_BOARD_CLOCK == SX126X_BOARD_CLOCK_TCXO);
    ESP_LOGI(TAG, "SX1262 clock: %s (fixed by SX126X_BOARD_CLOCK)", s_have_tcxo ? "TCXO" : "crystal");
#endif
    if (s_have_tcxo) {
        ESP_LOGI(TAG, "SX1262 TCXO: DIO3 voltage code %u, wake-up %u ms",
                 (unsigned)SX126X_BOARD_TCXO_VOLTAGE, (unsigned)SX126X_BOARD_TCXO_WAKEUP_MS);
    } else {
        ESP_LOGI(TAG, "SX1262 crystal: XTA / XTB trim %u", (unsigned)SX126X_BOARD_XTAL_TRIM);
    }
}

void SX126xIoInit( void )
{
    nss_set(1);
    p_io_expander->set_direction(EXPANDER_IO_RADIO_NSS, 1); //output
    p_io_expander->set_direction(EXPANDER_IO_RADIO_RST, 1); //output
    p_io_expander->set_direction(EXPANDER_IO_RADIO_BUSY, 0); //input
    p_io_expander->set_direction(EXPANDER_IO_RADIO_DIO_1, 0); //input
    sx126x_board_detect_clock();
}



void bsp_sx126x_init(void)
{
    if(init_flag){
        return;
    }
    init_flag = true;

    ESP_LOGI(TAG, "bsp sx126x init");
    
    board_res_desc_t *brd = bsp_board_get_description();

    p_io_expander = brd->io_expander_ops;

    radio_mutex =xSemaphoreCreateMutex();


    esp_err_t ret;
    spi_bus_config_t buscfg={
        .miso_io_num = brd->GPIO_SPI_MISO,
        .mosi_io_num = brd->GPIO_SPI_MOSI,
        .sclk_io_num = brd->GPIO_SPI_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1
    };

    //Initialize the SPI bus
    ret = spi_bus_initialize(HOST_ID, &buscfg, SPI_DMA_CH_AUTO);
	ESP_LOGI(TAG, "spi_bus_initialize=%d",ret);
	assert(ret==ESP_OK);

	spi_device_interface_config_t devcfg;
	memset( &devcfg, 0, sizeof( spi_device_interface_config_t ) );
	devcfg.clock_speed_hz = SPI_Frequency;
	// It does not work with hardware CS control.
	//devcfg.spics_io_num = SX126x_SPI_SELECT;
	// It does work with software CS control.
	devcfg.spics_io_num = -1;
	devcfg.queue_size = 7;
	devcfg.mode = 0;
	devcfg.flags = SPI_DEVICE_NO_DUMMY;

	//spi_device_handle_t handle;
	ret = spi_bus_add_device( HOST_ID, &devcfg, &SpiHandle);
	ESP_LOGI(TAG, "spi_bus_add_device=%d",ret);
	assert(ret==ESP_OK);

    SX126xIoInit();
}



void SX126xIoIrqInit( DioIrqHandler dioIrq )
{
    /* Clear any pending stale interrupts on the PCA9535 I/O expander */
    uint8_t dummy_pin_val = 0;
    if (p_io_expander && p_io_expander->read_input_pins) {
        p_io_expander->read_input_pins(&dummy_pin_val);
    }

    g_dioIrq = dioIrq;

    gpio_config_t io_conf = {};
    io_conf.intr_type = GPIO_INTR_NEGEDGE; //falling edge
    io_conf.pin_bit_mask = (1ULL << ESP32_EXPANDER_IO_INT);
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = 1;
    gpio_config(&io_conf);
    gpio_evt_queue = xQueueCreate(10, sizeof(uint32_t));
    xTaskCreate(expander_io_int, "expander_io_int", GPIO_QUEUE_STACK, NULL, 10, NULL);

    gpio_install_isr_service(0);
    gpio_isr_handler_add(ESP32_EXPANDER_IO_INT, gpio_isr_handler, (void*)ESP32_EXPANDER_IO_INT);
}

void SX126xIoDeInit( void )
{
}

void SX126xIoDbgInit( void )
{
}

void SX126xIoTcxoInit( void )
{
    /* [CISTERN PATCH] TCXO mode only on boards that have one (the chip is in STDBY_RC here).
     * The delay is given in steps of 15.625 us. Calibration afterwards: the start-up calibration
     * fails with a TCXO the chip did not know about yet. */
    if (s_have_tcxo) {
        SX126xSetDio3AsTcxoCtrl(SX126X_BOARD_TCXO_VOLTAGE, SX126xGetBoardTcxoWakeupTime() << 6);
    }

    CalibrationParams_t calibParam;
    calibParam.Value = 0x7F;
    SX126xCalibrate( calibParam );
}

uint32_t SX126xGetBoardTcxoWakeupTime( void )
{
    return s_have_tcxo ? SX126X_BOARD_TCXO_WAKEUP_MS : 0;
}

void SX126xIoRfSwitchInit( void )
{
    SX126xSetDio2AsRfSwitchCtrl( true );
}

RadioOperatingModes_t SX126xGetOperatingMode( void )
{
    return OperatingMode;
}

void SX126xSetOperatingMode( RadioOperatingModes_t mode )
{
    OperatingMode = mode;
}

void SX126xReset( void )
{
    vTaskDelay(10 / portTICK_PERIOD_MS);
    p_io_expander->set_level(EXPANDER_IO_RADIO_RST, 0);
    vTaskDelay(30 / portTICK_PERIOD_MS);
    p_io_expander->set_level(EXPANDER_IO_RADIO_RST, 1);
    vTaskDelay(20 / portTICK_PERIOD_MS);
}

void SX126xWaitOnBusy( void )
{
    uint8_t pin_val;
    int64_t start_us = esp_timer_get_time();
    while(1) {
        esp_err_t ret = p_io_expander->read_input_pins(&pin_val);
        if( ret == ESP_OK ) {
            if( !(pin_val & (0x01 << EXPANDER_IO_RADIO_BUSY)) ) {
                uint32_t waited_us = (uint32_t)(esp_timer_get_time() - start_us);
                if (waited_us > s_diag_busy_max_us) s_diag_busy_max_us = waited_us;
                return;
            }
        } else {
            s_diag_busy_read_err++;
        }
        vTaskDelay(2 / portTICK_PERIOD_MS);
    }
}

void SX126xWakeup( void )
{
    xSemaphoreTake(radio_mutex, portMAX_DELAY);
    nss_set(0);
    uint8_t tx_buf[2];
    tx_buf[0] = RADIO_GET_STATUS;
    tx_buf[1] = 0x00;
    spi_write_byte(( uint8_t *)tx_buf, sizeof(tx_buf));
    nss_set(1);
    xSemaphoreGive(radio_mutex);

    SX126xWaitOnBusy( );
    SX126xSetOperatingMode( MODE_STDBY_RC );

}

void SX126xWriteCommand( RadioCommands_t command, uint8_t *buffer, uint16_t size )
{
    SX126xCheckDeviceReady( );

    xSemaphoreTake(radio_mutex, portMAX_DELAY);
    nss_set(0);
    spi_write_byte(( uint8_t *)&command, 1);
    spi_write_byte( buffer, size);
    nss_set(1);
    xSemaphoreGive(radio_mutex);

    if( command != RADIO_SET_SLEEP )
    {
        SX126xWaitOnBusy( );
    }
}

uint8_t SX126xReadCommand( RadioCommands_t command, uint8_t *buffer, uint16_t size )
{
    uint8_t status = 0;

    SX126xCheckDeviceReady( );

    xSemaphoreTake(radio_mutex, portMAX_DELAY);
    nss_set(0);
    spi_write_byte(( uint8_t *)&command, 1);
    uint8_t data = 0x00;
    spi_transfer(&data, &status, 1);
    spi_read_byte(buffer, size);
    nss_set(1);
    xSemaphoreGive(radio_mutex);

    SX126xWaitOnBusy( );

    return status;
}

void SX126xWriteRegisters( uint16_t address, uint8_t *buffer, uint16_t size )
{
    SX126xCheckDeviceReady( );

    xSemaphoreTake(radio_mutex, portMAX_DELAY);
    nss_set(0);
    uint8_t tx_buf[3];
    tx_buf[0] = RADIO_WRITE_REGISTER;
    tx_buf[1] = ( address & 0xFF00 ) >> 8;
    tx_buf[2] = address & 0x00FF;
    spi_write_byte(( uint8_t *)tx_buf, 3);
    spi_write_byte( buffer, size);
    nss_set(1);
    xSemaphoreGive(radio_mutex);

    SX126xWaitOnBusy( );
}

void SX126xWriteRegister( uint16_t address, uint8_t value )
{
    SX126xWriteRegisters( address, &value, 1 );
}

void SX126xReadRegisters( uint16_t address, uint8_t *buffer, uint16_t size )
{
    SX126xCheckDeviceReady( );

    xSemaphoreTake(radio_mutex, portMAX_DELAY);
    nss_set(0);
    uint8_t tx_buf[4];
    tx_buf[0] = RADIO_READ_REGISTER;
    tx_buf[1] = ( address & 0xFF00 ) >> 8;
    tx_buf[2] = address & 0x00FF;
    tx_buf[3] = 0;
    spi_write_byte(( uint8_t *)tx_buf, 4);
    spi_read_byte(buffer, size);
    nss_set(1);
    xSemaphoreGive(radio_mutex);

    SX126xWaitOnBusy( );
}

uint8_t SX126xReadRegister( uint16_t address )
{
    uint8_t data;
    SX126xReadRegisters( address, &data, 1 );
    return data;
}

void SX126xWriteBuffer( uint8_t offset, uint8_t *buffer, uint8_t size )
{
    SX126xCheckDeviceReady( );

    xSemaphoreTake(radio_mutex, portMAX_DELAY);
    nss_set(0);
    uint8_t tx_buf[2];
    tx_buf[0] = RADIO_WRITE_BUFFER;
    tx_buf[1] = offset;
    spi_write_byte(( uint8_t *)tx_buf, sizeof(tx_buf));
    spi_write_byte( buffer, size);
    nss_set(1);
    xSemaphoreGive(radio_mutex);

    SX126xWaitOnBusy( );
}

void SX126xReadBuffer( uint8_t offset, uint8_t *buffer, uint8_t size )
{
    SX126xCheckDeviceReady( );

    xSemaphoreTake(radio_mutex, portMAX_DELAY);
    nss_set(0);
    uint8_t tx_buf[3];
    tx_buf[0] = RADIO_READ_BUFFER;
    tx_buf[1] = offset;
    tx_buf[2] = 0;
    spi_write_byte(( uint8_t *)tx_buf, sizeof(tx_buf));
    spi_read_byte(buffer, size);

    nss_set(1);
    xSemaphoreGive(radio_mutex);
    
    SX126xWaitOnBusy( );
}

void SX126xSetRfTxPower( int8_t power )
{
    SX126xSetTxParams( power, RADIO_RAMP_40_US );
}

uint8_t SX126xGetDeviceId( void )
{
    return SX1262;
}

void SX126xAntSwOn( void )
{
}

void SX126xAntSwOff( void )
{
}

bool SX126xCheckRfFrequency( uint32_t frequency )
{
    // Implement check. Currently all frequencies are supported
    return true;
}

uint32_t SX126xGetDio1PinState( void )
{
    uint8_t pin_val;
    esp_err_t ret = p_io_expander->read_input_pins(&pin_val);
    if( ret == ESP_OK ) {
        if( (pin_val & (0x01 << EXPANDER_IO_RADIO_DIO_1)) ) {
            return 1;
        }
    }
    return 0;
}
