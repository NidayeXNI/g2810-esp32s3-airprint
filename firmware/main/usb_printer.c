/* SPDX-License-Identifier: MIT */
/*
 * USB Host: 枚举 USB Printer Class (bInterfaceClass=0x07)，
 * 找到 bulk OUT / bulk IN 端点并声明接口。
 *
 * 关键稳定性设计（针对 G2810 连续多页打印时的 bulk OUT timeout）：
 * 1) ESP-IDF v5.4 USB Host 没有 usb_host_transfer_cancel()；取消 in-flight
 *    transfer 必须走 usb_host_endpoint_halt() + usb_host_endpoint_flush()
 *    （flush 会取消排队传输并触发 callback），等 callback 到位后再
 *    usb_host_endpoint_clear() 恢复端点。
 * 2) 绝不在 transfer 仍 in-flight 时调用 usb_host_transfer_free()，
 *    否则 TLSF 堆元数据被破坏，下一次 malloc（常为 Wi-Fi 收包）触发
 *    assert failed: remove_free_block 崩溃重启。
 * 3) control transfer 使用常驻对象 p->ctrl 与独立 ctrl_done 信号量，
 *    不与 bulk 传输共用 tx_done；超时不释放，等待回调或设备移除。
 * 4) mutex 串行化所有传输与 close_device；usb_client_task 用非阻塞
 *    take 尝试 close，避免阻塞 handle_events 导致 callback 无法触发。
 * 5) transfer 对象与 data_buffer 由 USB Host 库在内部 SRAM 分配，
 *    符合 GDMA 描述符/缓冲必须在内部 SRAM 的硬约束。
 */
#include "usb_printer.h"
#include "usb/usb_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "usb_printer";
#define TX_CHUNK      (16 * 1024)
#define RX_SIZE       1024
#define TX_TIMEOUT_MS 30000       /* 打印机忙时容忍更长 NAK，超时后安全中止 */
#define TX_ABORT_MS   2000

typedef struct {
    usb_host_client_handle_t client;
    usb_device_handle_t      dev;
    uint8_t  addr;
    uint8_t  iface;
    uint8_t  alt;
    uint8_t  ep_out;
    uint8_t  ep_in;
    bool     opened;
    bool     claimed;
    bool     need_open;
    bool     need_close;
    usb_transfer_t *tx;
    usb_transfer_t *rx;
    usb_transfer_t *ctrl;
    SemaphoreHandle_t tx_done;
    SemaphoreHandle_t rx_done;
    SemaphoreHandle_t ctrl_done;
    SemaphoreHandle_t mutex;
    volatile int tx_status;
    volatile int ctrl_status;
} printer_dev_t;

static printer_dev_t s_p;
static EventGroupHandle_t s_usb_evt;
#define USB_HOST_INSTALLED_BIT BIT0

/* 无锁的“打印机在线”标志：传输进行中 s_p.mutex 会被长时间持有（单块 16 KB + 最长 30 s 等 NAK），
 * IPP 属性查询若去抢 mutex 会超时并误报 offline-report，导致 iOS 认为打印机不可用。
 * 这里只由 usb_client_task 在 claim 成功/设备拔出时更新，读侧无锁。 */
static volatile bool s_usb_up;

static void tx_cb(usb_transfer_t *t)
{
    s_p.tx_status = t->status;
    if (t->status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGW(TAG, "bulk OUT status=%d actual=%u", t->status, (unsigned)t->actual_num_bytes);
    }
    /* 回调运行在 usb_host_client_handle_events 的任务上下文，不是 ISR */
    xSemaphoreGive(s_p.tx_done);
}

static void rx_cb(usb_transfer_t *t)
{
    if (t->status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGW(TAG, "bulk IN status=%d", t->status);
    }
    xSemaphoreGive(s_p.rx_done);
}

static void ctrl_cb(usb_transfer_t *t)
{
    s_p.ctrl_status = t->status;
    xSemaphoreGive(s_p.ctrl_done);
}

static void client_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    printer_dev_t *p = (printer_dev_t *)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        p->addr = msg->new_dev.address;
        p->need_open = true;               /* 回调里不阻塞，置标志由任务处理 */
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        p->need_close = true;
    }
}

static inline void drain_sem(SemaphoreHandle_t s)
{
    if (s) xSemaphoreTake(s, 0);
}

/* 中止 bulk OUT 管道上排队/卡住的 transfer，并等待回调退出 in-flight。
 * 调用者必须已持有 s_p.mutex。 */
static void abort_bulk_out_locked(printer_dev_t *p)
{
    if (!p->dev || !p->ep_out) return;
    esp_err_t ret = usb_host_endpoint_halt(p->dev, p->ep_out);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "endpoint halt: %s", esp_err_to_name(ret));
    }
    ret = usb_host_endpoint_flush(p->dev, p->ep_out);   /* 取消排队 transfer 并触发 tx_cb */
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "endpoint flush: %s", esp_err_to_name(ret));
    }
    if (p->tx_done) {
        xSemaphoreTake(p->tx_done, pdMS_TO_TICKS(TX_ABORT_MS));
        drain_sem(p->tx_done);
    }
    ret = usb_host_endpoint_clear(p->dev, p->ep_out);   /* 恢复端点，允许后续 submit */
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "endpoint clear: %s", esp_err_to_name(ret));
    }
}

/* 解析配置描述符，找 Printer Class 接口与 bulk 端点。
 * 描述符遍历写法参照 ESP-IDF 官方 USB Host 类驱动示例。 */
static esp_err_t open_device(printer_dev_t *p)
{
    if (xSemaphoreTake(p->mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (p->opened) { xSemaphoreGive(p->mutex); return ESP_OK; }

    esp_err_t ret = usb_host_device_open(p->client, p->addr, &p->dev);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "open: %s", esp_err_to_name(ret)); xSemaphoreGive(p->mutex); return ret; }
    p->opened = true;

    /* 打印 VID/PID，便于确认接入的是 G2810 (04A9:183A) 而非其他设备 */
    const usb_device_desc_t *dev_desc = NULL;
    if (usb_host_get_device_descriptor(p->dev, &dev_desc) == ESP_OK && dev_desc) {
        ESP_LOGI(TAG, "USB device VID=0x%04x PID=0x%04x (expect 04a9:183a for G2810)",
                 dev_desc->idVendor, dev_desc->idProduct);
    }

    const usb_config_desc_t *cfg = NULL;
    ret = usb_host_get_active_config_descriptor(p->dev, &cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "cfg desc: %s", esp_err_to_name(ret));
        xSemaphoreGive(p->mutex);
        return ret;
    }

    int off = 0;
    const usb_standard_desc_t *d = (const usb_standard_desc_t *)cfg;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &off)) != NULL) {
        if (d->bDescriptorType != USB_B_DESCRIPTOR_TYPE_INTERFACE) continue;
        const usb_intf_desc_t *intf = (const usb_intf_desc_t *)d;
        if (intf->bInterfaceClass != 0x07) continue;      /* 0x07 = Printer Class */

        p->iface = intf->bInterfaceNumber;
        p->alt   = intf->bAlternateSetting;

        int eoff = off;
        const usb_standard_desc_t *e = d;
        while ((e = usb_parse_next_descriptor(e, cfg->wTotalLength, &eoff)) != NULL) {
            if (e->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) break;
            if (e->bDescriptorType != USB_B_DESCRIPTOR_TYPE_ENDPOINT) continue;
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)e;
            bool bulk = (ep->bmAttributes & 0x03) == 0x02;
            bool is_in = (ep->bEndpointAddress & 0x80) != 0;
            if (bulk && !is_in && p->ep_out == 0) p->ep_out = ep->bEndpointAddress;
            if (bulk &&  is_in && p->ep_in  == 0) p->ep_in  = ep->bEndpointAddress;
        }
        if (p->ep_out) break;
    }

    if (p->ep_out == 0) {
        ESP_LOGE(TAG, "no bulk OUT endpoint on printer class interface");
        xSemaphoreGive(p->mutex);
        return ESP_ERR_NOT_FOUND;
    }

    ret = usb_host_interface_claim(p->client, p->dev, p->iface, p->alt);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "claim: %s", esp_err_to_name(ret));
        xSemaphoreGive(p->mutex);
        return ret;
    }
    p->claimed = true;

    ret = usb_host_transfer_alloc(TX_CHUNK, 0, &p->tx);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "tx alloc: %s", esp_err_to_name(ret)); xSemaphoreGive(p->mutex); return ret; }
    if (p->ep_in) {
        ret = usb_host_transfer_alloc(RX_SIZE, 0, &p->rx);
        if (ret != ESP_OK) { ESP_LOGE(TAG, "rx alloc: %s", esp_err_to_name(ret)); xSemaphoreGive(p->mutex); return ret; }
    }
    ret = usb_host_transfer_alloc(8, 0, &p->ctrl);      /* 常驻控制传输对象，绝不 in-flight 时释放 */
    if (ret != ESP_OK) { ESP_LOGE(TAG, "ctrl alloc: %s", esp_err_to_name(ret)); xSemaphoreGive(p->mutex); return ret; }

    p->tx_done    = xSemaphoreCreateBinary();
    p->rx_done    = xSemaphoreCreateBinary();
    p->ctrl_done  = xSemaphoreCreateBinary();
    ESP_LOGI(TAG, "printer ready: iface=%u alt=%u EP_OUT=0x%02x EP_IN=0x%02x",
             p->iface, p->alt, p->ep_out, p->ep_in);
    s_usb_up = true;
    xSemaphoreGive(p->mutex);
    return ESP_OK;
}

static void close_device(printer_dev_t *p)
{
    s_usb_up = false;                      /* 设备已拔出/移除，先对外报告离线 */
    if (xSemaphoreTake(p->mutex, 0) != pdTRUE) return;   /* HTTP 侧传输进行中，下轮再试 */
    if (!p->opened) { xSemaphoreGive(p->mutex); return; }

    if (p->claimed) {
        if (p->ep_out) { usb_host_endpoint_halt(p->dev, p->ep_out); usb_host_endpoint_flush(p->dev, p->ep_out); }
        if (p->ep_in)  { usb_host_endpoint_halt(p->dev, p->ep_in);  usb_host_endpoint_flush(p->dev, p->ep_in);  }
        usb_host_interface_release(p->client, p->dev, p->iface);
    }
    usb_host_device_close(p->client, p->dev);
    if (p->tx)   usb_host_transfer_free(p->tx);
    if (p->rx)   usb_host_transfer_free(p->rx);
    if (p->ctrl) usb_host_transfer_free(p->ctrl);
    if (p->tx_done)   vSemaphoreDelete(p->tx_done);
    if (p->rx_done)   vSemaphoreDelete(p->rx_done);
    if (p->ctrl_done) vSemaphoreDelete(p->ctrl_done);
    usb_host_client_handle_t saved_client = p->client;
    SemaphoreHandle_t saved_mutex = p->mutex;
    memset(p, 0, sizeof(*p));
    p->client = saved_client;              /* 客户端句柄必须保留，不能随设备一起清掉 */
    p->mutex  = saved_mutex;
    xSemaphoreGive(p->mutex);
}

/* usb_host_install 必须在 daemon 任务内先完成，再通知 client 注册；
 * 否则 daemon 早于 install 调 handle_events 会持续返回错误并忙等，占满 CPU0 触发看门狗。 */
static void usb_lib_daemon(void *arg)
{
    usb_host_config_t host_cfg = { .intr_flags = ESP_INTR_FLAG_LEVEL1 };
    esp_err_t ret = usb_host_install(&host_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install: %s", esp_err_to_name(ret));
        vTaskDelete(NULL);
    }
    xEventGroupSetBits(s_usb_evt, USB_HOST_INSTALLED_BIT);

    for (;;) {
        uint32_t flags = 0;
        ret = usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "host events: %s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
    }
}

static void usb_client_task(void *arg)
{
    xEventGroupWaitBits(s_usb_evt, USB_HOST_INSTALLED_BIT, pdFALSE, pdFALSE, portMAX_DELAY);

    usb_host_client_config_t ccfg = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = { .client_event_callback = client_cb, .callback_arg = &s_p },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&ccfg, &s_p.client));

    for (;;) {
        if (s_p.need_open)  { s_p.need_open  = false; open_device(&s_p); }
        if (s_p.need_close) { s_p.need_close = false; close_device(&s_p); }
        usb_host_client_handle_events(s_p.client, pdMS_TO_TICKS(100));
    }
}

static SemaphoreHandle_t s_job_lock;
static volatile bool     s_job_busy;

esp_err_t print_job_lock(uint32_t timeout_ms)
{
    if (!s_job_lock) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_job_lock, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return ESP_ERR_TIMEOUT;
    s_job_busy = true;
    return ESP_OK;
}

void print_job_unlock(void)
{
    s_job_busy = false;
    if (s_job_lock) xSemaphoreGive(s_job_lock);
}

bool print_job_busy(void) { return s_job_busy; }

esp_err_t usb_printer_init(void)
{
    memset(&s_p, 0, sizeof(s_p));
    s_p.mutex = xSemaphoreCreateMutex();
    if (!s_p.mutex) return ESP_ERR_NO_MEM;
    s_job_lock = xSemaphoreCreateMutex();
    if (!s_job_lock) return ESP_ERR_NO_MEM;
    s_usb_evt = xEventGroupCreate();
    if (!s_usb_evt) return ESP_ERR_NO_MEM;
    xTaskCreatePinnedToCore(usb_lib_daemon, "usb_daemon", 8192, NULL, 6, NULL, 0);
    xTaskCreatePinnedToCore(usb_client_task, "usb_client", 8192, NULL, 5, NULL, 0);
    return ESP_OK;
}

bool usb_printer_ready(void)
{
    return s_usb_up;
}

static esp_err_t write_locked(const uint8_t *data, size_t len)
{
    printer_dev_t *p = &s_p;
    if (!p->claimed || !p->tx || !p->dev) return ESP_ERR_INVALID_STATE;
    drain_sem(p->tx_done);

    while (len) {
        size_t n = len > TX_CHUNK ? TX_CHUNK : len;
        memcpy(p->tx->data_buffer, data, n);
        p->tx->num_bytes        = n;
        p->tx->device_handle    = p->dev;
        p->tx->bEndpointAddress = p->ep_out;
        p->tx->callback         = tx_cb;
        p->tx->context          = p;
        p->tx_status            = -1;

        esp_err_t ret = usb_host_transfer_submit(p->tx);
        if (ret == ESP_ERR_NOT_FINISHED) {
            /* 上一次传输尚未回调，先按规范 halt+flush 清理，再重试一次 */
            ESP_LOGW(TAG, "tx already in-flight, aborting stale transfer");
            abort_bulk_out_locked(p);
            drain_sem(p->tx_done);
            ret = usb_host_transfer_submit(p->tx);
        }
        if (ret != ESP_OK) { ESP_LOGE(TAG, "submit: %s", esp_err_to_name(ret)); return ret; }

        if (xSemaphoreTake(p->tx_done, pdMS_TO_TICKS(TX_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGE(TAG, "bulk OUT timeout, aborting endpoint");
            abort_bulk_out_locked(p);
            return ESP_ERR_TIMEOUT;
        }
        if (p->tx_status != USB_TRANSFER_STATUS_COMPLETED) {
            ESP_LOGE(TAG, "bulk OUT failed status=%d", p->tx_status);
            abort_bulk_out_locked(p);
            return ESP_ERR_INVALID_RESPONSE;
        }
        data += n;
        len  -= n;
    }
    return ESP_OK;
}

esp_err_t usb_printer_write(const uint8_t *data, size_t len)
{
    if (!data || !len) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_p.mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t ret = write_locked(data, len);
    xSemaphoreGive(s_p.mutex);
    return ret;
}

esp_err_t usb_printer_read_status(uint8_t *buf, size_t buf_size, size_t *out_len)
{
    if (xSemaphoreTake(s_p.mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
    printer_dev_t *p = &s_p;
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (p->claimed && p->rx && p->ep_in && p->dev && buf && out_len) {
        drain_sem(p->rx_done);
        p->rx->num_bytes        = 0;
        p->rx->device_handle    = p->dev;
        p->rx->bEndpointAddress = p->ep_in;
        p->rx->callback         = rx_cb;
        p->rx->context          = p;
        ret = usb_host_transfer_submit(p->rx);
        if (ret == ESP_OK) {
            if (xSemaphoreTake(p->rx_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
                usb_host_endpoint_halt(p->dev, p->ep_in);
                usb_host_endpoint_flush(p->dev, p->ep_in);
                xSemaphoreTake(p->rx_done, pdMS_TO_TICKS(TX_ABORT_MS));
                usb_host_endpoint_clear(p->dev, p->ep_in);
                ret = ESP_ERR_TIMEOUT;
            } else {
                size_t n = p->rx->actual_num_bytes;
                if (n > buf_size) n = buf_size;
                memcpy(buf, p->rx->data_buffer, n);
                *out_len = n;
            }
        }
    }
    xSemaphoreGive(s_p.mutex);
    return ret;
}

static esp_err_t soft_reset_locked(printer_dev_t *p)
{
    if (!p->opened || !p->ctrl || !p->dev || !p->client) return ESP_ERR_INVALID_STATE;
    drain_sem(p->ctrl_done);
    /* setup packet 按小端手工组字节，避免依赖结构体位域布局 */
    uint8_t *setup = (uint8_t *)p->ctrl->data_buffer;
    setup[0] = 0x21;             /* bmRequestType: host->device, class, interface */
    setup[1] = 0x02;             /* bRequest: SOFT_RESET */
    setup[2] = 0; setup[3] = 0;  /* wValue */
    setup[4] = p->iface; setup[5] = 0;  /* wIndex = interface */
    setup[6] = 0; setup[7] = 0;  /* wLength */
    p->ctrl->num_bytes        = 8;
    p->ctrl->device_handle    = p->dev;
    p->ctrl->bEndpointAddress = 0;              /* control EP0 */
    p->ctrl->callback         = ctrl_cb;
    p->ctrl->context          = p;
    p->ctrl_status            = -1;
    esp_err_t ret = usb_host_transfer_submit_control(p->client, p->ctrl);
    if (ret == ESP_ERR_NOT_FINISHED) {
        ESP_LOGW(TAG, "soft reset control transfer still in-flight");
        return ret;
    }
    if (ret != ESP_OK) return ret;
    if (xSemaphoreTake(p->ctrl_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
        /* 绝不释放仍 in-flight 的控制传输对象；等后续回调或设备移除 */
        ESP_LOGW(TAG, "soft reset timeout (transfer kept alive)");
        return ESP_ERR_TIMEOUT;
    }
    return p->ctrl_status == USB_TRANSFER_STATUS_COMPLETED ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t usb_printer_soft_reset(void)
{
    if (xSemaphoreTake(s_p.mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t ret = soft_reset_locked(&s_p);
    xSemaphoreGive(s_p.mutex);
    return ret;
}

/* 作业失败后的统一恢复：先清理 bulk OUT 管道，再发 SOFT_RESET */
esp_err_t usb_printer_recover(void)
{
    if (xSemaphoreTake(s_p.mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
    abort_bulk_out_locked(&s_p);
    esp_err_t ret = soft_reset_locked(&s_p);
    xSemaphoreGive(s_p.mutex);
    return ret;
}
