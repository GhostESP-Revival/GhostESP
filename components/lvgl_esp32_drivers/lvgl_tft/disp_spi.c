/**
 * @file disp_spi.c
 *
 */

/*********************
 *      INCLUDES
 *********************/
#include "esp_system.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "soc/soc_caps.h"
#include <stdbool.h>
#if defined(CONFIG_IDF_TARGET_ESP32S3) && defined(CONFIG_LV_DISPLAY_USE_SPI_MISO) && \
    defined(CONFIG_LV_DISP_PIN_DC) && defined(CONFIG_LV_DISP_SPI_MISO) && \
    (CONFIG_LV_DISP_PIN_DC == CONFIG_LV_DISP_SPI_MISO)
#include <soc/gpio_reg.h>
#define DISP_SPI_SHARED_DC_MISO 1
#endif

#define TAG "disp_spi"

#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#ifdef LV_LVGL_H_INCLUDE_SIMPLE
#include "lvgl.h"
#else
#include "lvgl/lvgl.h"
#endif

#include "disp_spi.h"
#include "disp_driver.h"
#include "sdkconfig.h"

#include "../lvgl_helpers.h"
#include "../lvgl_spi_conf.h"

/******************************************************************************
 * Notes about DMA spi_transaction_ext_t structure pooling
 * 
 * An xQueue is used to hold a pool of reusable SPI spi_transaction_ext_t 
 * structures that get used for all DMA SPI transactions. While an xQueue may 
 * seem like overkill it is an already built-in RTOS feature that comes at 
 * little cost. xQueues are also ISR safe if it ever becomes necessary to 
 * access the pool in the ISR callback.
 * 
 * When a DMA request is sent, a transaction structure is removed from the 
 * pool, filled out, and passed off to the esp32 SPI driver. Later, when 
 * servicing pending SPI transaction results, the transaction structure is 
 * recycled back into the pool for later reuse. This matches the DMA SPI 
 * transaction life cycle requirements of the esp32 SPI driver.
 * 
 * When polling or synchronously sending SPI requests, and as required by the 
 * esp32 SPI driver, all pending DMA transactions are first serviced. Then the 
 * polling SPI request takes place. 
 * 
 * When sending an asynchronous DMA SPI request, if the pool is empty, some 
 * small percentage of pending transactions are first serviced before sending 
 * any new DMA SPI transactions. Not too many and not too few as this balance 
 * controls DMA transaction latency.
 * 
 * It is therefore not the design that all pending transactions must be 
 * serviced and placed back into the pool with DMA SPI requests - that 
 * will happen eventually. The pool just needs to contain enough to float some 
 * number of in-flight SPI requests to speed up the overall DMA SPI data rate 
 * and reduce transaction latency. If however a display driver uses some 
 * polling SPI requests or calls disp_wait_for_pending_transactions() directly,
 * the pool will reach the full state more often and speed up DMA queuing.
 * 
 *****************************************************************************/

/*********************
 *      DEFINES
 *********************/
#define SPI_TRANSACTION_POOL_SIZE 16	/* maximum number of DMA transactions simultaneously in-flight */

/* DMA Transactions to reserve before queueing additional DMA transactions. A 1/10th seems to be a good balance. Too many (or all) and it will increase latency. */
#define SPI_TRANSACTION_POOL_RESERVE_PERCENTAGE 10
#if SPI_TRANSACTION_POOL_SIZE >= SPI_TRANSACTION_POOL_RESERVE_PERCENTAGE
#define SPI_TRANSACTION_POOL_RESERVE (SPI_TRANSACTION_POOL_SIZE / SPI_TRANSACTION_POOL_RESERVE_PERCENTAGE)	
#else
#define SPI_TRANSACTION_POOL_RESERVE 1	/* defines minimum size */
#endif

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/
static void spi_ready (spi_transaction_t *trans);
static void disp_spi_signal_flush_ready(void);
static int disp_spi_get_mode(void);
#if defined(DISP_SPI_SHARED_DC_MISO)
static void IRAM_ATTR disp_spi_shared_dc_pre(spi_transaction_t *trans);
static inline void disp_spi_shared_dc_set_output(bool output);
#endif

/**********************
 *  STATIC VARIABLES
 **********************/
static spi_host_device_t spi_host;
static spi_device_handle_t spi;
static QueueHandle_t TransactionPool = NULL;
static transaction_cb_t chained_post_cb;

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/
esp_err_t disp_spi_add_device_config(spi_host_device_t host, spi_device_interface_config_t *devcfg)
{
    spi_host=host;
    chained_post_cb=devcfg->post_cb;
    devcfg->post_cb=spi_ready;
    esp_err_t ret=spi_bus_add_device(host, devcfg, &spi);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %s", esp_err_to_name(ret));
        return ret;
    }
    return ESP_OK;
}

esp_err_t disp_spi_add_device(spi_host_device_t host)
{
    return disp_spi_add_device_with_speed(host, SPI_TFT_CLOCK_SPEED_HZ);
}

esp_err_t disp_spi_add_device_with_speed(spi_host_device_t host, int clock_speed_hz)
{
    int spi_mode = disp_spi_get_mode();
    ESP_LOGD(TAG, "Adding SPI device");
    ESP_LOGD(TAG, "Clock speed: %dHz, mode: %d, CS pin: %d",
        clock_speed_hz, spi_mode, DISP_SPI_CS);

    spi_device_interface_config_t devcfg={
        .clock_speed_hz = clock_speed_hz,
        .mode = spi_mode,
        .spics_io_num=DISP_SPI_CS,
        .input_delay_ns=DISP_SPI_INPUT_DELAY_NS,
        .queue_size=SPI_TRANSACTION_POOL_SIZE,
 #if defined(DISP_SPI_SHARED_DC_MISO)
        .pre_cb=disp_spi_shared_dc_pre,
 #else
        .pre_cb=NULL,
 #endif
        .post_cb=NULL,
#if defined(DISP_SPI_HALF_DUPLEX)
        .flags = SPI_DEVICE_NO_DUMMY | SPI_DEVICE_HALFDUPLEX,
#else
	#if defined (CONFIG_LV_TFT_DISPLAY_CONTROLLER_FT81X)
		.flags = 0,
	#elif defined (CONFIG_LV_TFT_DISPLAY_CONTROLLER_RA8875)
        .flags = SPI_DEVICE_NO_DUMMY,
	#endif
#endif
    };

    esp_err_t ret = disp_spi_add_device_config(host, &devcfg);
    if (ret != ESP_OK) {
        return ret;
    }

	/* create the transaction pool and fill it with ptrs to spi_transaction_ext_t to reuse */
	if(TransactionPool == NULL) {
		TransactionPool = xQueueCreate(SPI_TRANSACTION_POOL_SIZE, sizeof(spi_transaction_ext_t*));
		assert(TransactionPool != NULL);
		for (size_t i = 0; i < SPI_TRANSACTION_POOL_SIZE; i++)
		{
			spi_transaction_ext_t* pTransaction = (spi_transaction_ext_t*)heap_caps_malloc(sizeof(spi_transaction_ext_t), MALLOC_CAP_DMA);
			assert(pTransaction != NULL);
			memset(pTransaction, 0, sizeof(spi_transaction_ext_t));
			xQueueSend(TransactionPool, &pTransaction, portMAX_DELAY);
		}
	}

    return ESP_OK;
}

static int disp_spi_get_mode(void)
{
#if defined(CONFIG_ARDUINO_NESSO_N1) || defined(CONFIG_M5STACK_STICKS3)
    return 0; /* this panel has a chip select and needs SPI mode 0 */
#endif
#if defined(CONFIG_LV_TFT_DISPLAY_CONTROLLER_ST7789) && defined(CONFIG_BUILD_CONFIG_TEMPLATE)
    if (strcmp(CONFIG_BUILD_CONFIG_TEMPLATE, "NM-CYD-C5") == 0) {
        return 0;
    }
    /* Sputnik 1.9" ST7789T3 panel (ZH19006C30) requires SPI mode 0; the
     * driver default mode 2 (CPOL=1,CPHA=0) is never latched by the panel. */
    if (strcmp(CONFIG_BUILD_CONFIG_TEMPLATE, "Sputnik_SCR") == 0 ||
        strcmp(CONFIG_BUILD_CONFIG_TEMPLATE, "Sputnik_SCR_Peer") == 0 ||
        ((CONFIG_LV_DISP_SPI_CLK == 12) &&
         strcmp(CONFIG_BUILD_CONFIG_TEMPLATE, "default.esp32c5") == 0)) {
        return 0;
    }
#endif
    return SPI_TFT_SPI_MODE;
}

void disp_spi_change_device_speed(int clock_speed_hz)
{
    if (clock_speed_hz <= 0) {
        clock_speed_hz = SPI_TFT_CLOCK_SPEED_HZ;
    }
    ESP_LOGI(TAG, "Changing SPI device clock speed: %d", clock_speed_hz);
    disp_spi_remove_device();
    disp_spi_add_device_with_speed(spi_host, clock_speed_hz);
}

esp_err_t disp_spi_remove_device()
{
    if (spi == NULL) {
        return ESP_OK;
    }

    /* Wait for previous pending transaction results */
    disp_wait_for_pending_transactions();

    esp_err_t ret=spi_bus_remove_device(spi);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to remove display SPI device: %s", esp_err_to_name(ret));
        return ret;
    }
    spi = NULL;  // clear handle so it can be reinitialized during resume
    /* Transaction descriptors contain no bus state; retain them so display
     * reattachment after an SD mount does not need more DMA-capable RAM. */
    return ESP_OK;
}

void disp_spi_transaction(const uint8_t *data, size_t length,
    disp_spi_send_flag_t flags, uint8_t *out,
    uint64_t addr, uint8_t dummy_bits)
{
    if (0 == length) {
        return;
    }

    spi_transaction_ext_t t = {0};

    /* transaction length is in bits */
    t.base.length = length * 8;

    if (length <= 4 && data != NULL) {
        t.base.flags = SPI_TRANS_USE_TXDATA;
        memcpy(t.base.tx_data, data, length);
    } else {
        t.base.tx_buffer = data;
    }

    if (flags & DISP_SPI_RECEIVE) {
        assert(out != NULL && (flags & (DISP_SPI_SEND_POLLING | DISP_SPI_SEND_SYNCHRONOUS)));
        t.base.rx_buffer = out;

#if defined(DISP_SPI_HALF_DUPLEX)
		t.base.rxlength = t.base.length;
		t.base.length = 0;	/* no MOSI phase in half-duplex reads */
#else
		t.base.rxlength = 0; /* in full-duplex mode, zero means same as tx length */
#endif
    }

    if (flags & DISP_SPI_ADDRESS_8) {
        t.address_bits = 8;
    } else if (flags & DISP_SPI_ADDRESS_16) {
        t.address_bits = 16;
    } else if (flags & DISP_SPI_ADDRESS_24) {
        t.address_bits = 24;
    } else if (flags & DISP_SPI_ADDRESS_32) {
        t.address_bits = 32;
    }
    if (t.address_bits) {
        t.base.addr = addr;
        t.base.flags |= SPI_TRANS_VARIABLE_ADDR;
    }

#if defined(DISP_SPI_HALF_DUPLEX)
	if (flags & DISP_SPI_MODE_DIO) {
		t.base.flags |= SPI_TRANS_MODE_DIO;
	} else if (flags & DISP_SPI_MODE_QIO) {
		t.base.flags |= SPI_TRANS_MODE_QIO;
	}

	if (flags & DISP_SPI_MODE_DIOQIO_ADDR) {
		t.base.flags |= SPI_TRANS_MODE_DIOQIO_ADDR;
	}

	if ((flags & DISP_SPI_VARIABLE_DUMMY) && dummy_bits) {
		t.dummy_bits = dummy_bits;
		t.base.flags |= SPI_TRANS_VARIABLE_DUMMY;
	}
#endif

    /* Save flags for pre/post transaction processing */
    t.base.user = (void *) flags;

#if defined(SPI_TRANS_DMA_USE_PSRAM) && defined(SOC_PSRAM_DMA_CAPABLE) && SOC_PSRAM_DMA_CAPABLE
    /* LVGL draw buffers live in PSRAM on SPIRAM builds. Without this flag the
     * SPI driver bounces every chunk through a fresh internal DMA buffer at
     * queue time; once BLE/Wi-Fi have eaten the internal heap that alloc fails
     * and a dropped DISP_SPI_SIGNAL_FLUSH transaction freezes LVGL for good.
     * The flag is only consulted for external-RAM pointers, so internal
     * buffers (and chips without PSRAM DMA) are unaffected. */
    t.base.flags |= SPI_TRANS_DMA_USE_PSRAM;
#endif

    /* Poll/Complete/Queue transaction */
    if (flags & DISP_SPI_SEND_POLLING) {
		disp_wait_for_pending_transactions();	/* before polling, all previous pending transactions need to be serviced */
        spi_device_polling_transmit(spi, (spi_transaction_t *) &t);
    } else if (flags & DISP_SPI_SEND_SYNCHRONOUS) {
		disp_wait_for_pending_transactions();	/* before synchronous queueing, all previous pending transactions need to be serviced */
        spi_device_transmit(spi, (spi_transaction_t *) &t);
    } else {
		
		/* if necessary, ensure we can queue new transactions by servicing some previous transactions */
		if(uxQueueMessagesWaiting(TransactionPool) == 0) {
			spi_transaction_t *presult;
			while(uxQueueMessagesWaiting(TransactionPool) < SPI_TRANSACTION_POOL_RESERVE) {
				if (spi_device_get_trans_result(spi, &presult, 1) == ESP_OK) {
					xQueueSend(TransactionPool, &presult, portMAX_DELAY);	/* back to the pool to be reused */
				}
			}
		}

		spi_transaction_ext_t *pTransaction = NULL;
		xQueueReceive(TransactionPool, &pTransaction, portMAX_DELAY);
        memcpy(pTransaction, &t, sizeof(t));
        if (spi_device_queue_trans(spi, (spi_transaction_t *) pTransaction, portMAX_DELAY) != ESP_OK) {
			xQueueSend(TransactionPool, &pTransaction, portMAX_DELAY);	/* send failed transaction back to the pool to be reused */
			if (flags & DISP_SPI_SIGNAL_FLUSH) {
				/* The flush-complete callback rides on this transaction's
				 * post_cb; if it never runs, LVGL waits on the flush forever.
				 * Signal ready so a failed queue drops a frame instead of
				 * freezing the UI. */
				disp_spi_signal_flush_ready();
			}
        }
    }
}


void disp_wait_for_pending_transactions(void)
{
    spi_transaction_t *presult;

	if (TransactionPool == NULL) {
		return;
	}

	while(uxQueueMessagesWaiting(TransactionPool) < SPI_TRANSACTION_POOL_SIZE) {	/* service until the transaction reuse pool is full again */
        if (spi_device_get_trans_result(spi, &presult, 1) == ESP_OK) {
			xQueueSend(TransactionPool, &presult, portMAX_DELAY);
        }
    }
}

void disp_spi_acquire(void)
{
    esp_err_t ret = spi_device_acquire_bus(spi, portMAX_DELAY);
    assert(ret == ESP_OK);
}

void disp_spi_release(void)
{
    spi_device_release_bus(spi);
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

static void disp_spi_signal_flush_ready(void)
{
    lv_disp_t * disp = NULL;

#if (LVGL_VERSION_MAJOR >= 7)
    disp = _lv_refr_get_disp_refreshing();
#else /* Before v7 */
    disp = lv_refr_get_disp_refreshing();
#endif

    if (!disp) {
        return;
    }

#if LVGL_VERSION_MAJOR < 8
    lv_disp_flush_ready(&disp->driver);
#else
    lv_disp_flush_ready(disp->driver);
#endif
}

static void IRAM_ATTR spi_ready(spi_transaction_t *trans)
{
    disp_spi_send_flag_t flags = (disp_spi_send_flag_t) trans->user;

#if defined(DISP_SPI_SHARED_DC_MISO)
    /* GPIO35 is SD MISO while the display is idle. Return it to input after
     * every display transaction so an SD transfer can drive the shared pin. */
    disp_spi_shared_dc_set_output(false);
#endif

    if (flags & DISP_SPI_SIGNAL_FLUSH) {
        disp_spi_signal_flush_ready();
    }

    if (chained_post_cb) {
        chained_post_cb(trans);
    }
}

#if defined(DISP_SPI_SHARED_DC_MISO)
static inline void disp_spi_shared_dc_set_output(bool output)
{
    const uint32_t mask = 1u << (GPIO_NUM_35 & 31);
    *(volatile uint32_t *)(output ? GPIO_ENABLE1_W1TS_REG : GPIO_ENABLE1_W1TC_REG) = mask;
}

static void IRAM_ATTR disp_spi_shared_dc_pre(spi_transaction_t *trans)
{
    (void)trans;
    /* The ILI9342 D/C level was set by the panel driver before queuing the
     * transaction. Enable GPIO35 output only for the active display CS. */
    disp_spi_shared_dc_set_output(true);
}
#endif
