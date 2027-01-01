//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : power_ip5306.c
//--------------------------------------------------------------
// Драйвер IP5306 (контроллер пауэрбанка): I2C, повышение и удержание включения, биты заряда/полного, VBUS.
//==============================================================

#include "power_ip5306.h"

#include "app_config.h"
#include "driver/i2c_master.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "ip5306";

/* Переживает сброс (память RTC_NOINIT). Устанавливается на время выполнения
 * чтения регистра IP5306: если плата сбрасывается сторожевым таймером прерываний
 * во время чтения, флаг остаётся установленным, и следующая загрузка сообщает об
 * этом. Так был отслежен «сброс при отключении USB» — при пропадании VBUS
 * просаживаются и линия 5 В, и шина I2C. */
RTC_NOINIT_ATTR static uint32_t s_i2c_busy;
RTC_NOINIT_ATTR static uint32_t s_i2c_reads;
RTC_NOINIT_ATTR static uint32_t s_i2c_magic;
#define I2C_MARK_MAGIC 0x13572468u
static bool s_mark_reported;

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool s_present;
/* Все обращения к IP5306 идут из нескольких задач (логика, notify, modem,
 * httpd). Сериализуем их и не даём HTTPD ждать шину дольше 200 мс. */
static SemaphoreHandle_t s_i2c_mux;
/* Последнее значение SYS_CTL0; страница показывает бит 5 (повышение) и бит 1 (удержание включения). */
static int s_ctl0 = -1;

int ip5306_read_reg(uint8_t reg)
{
    if (!s_dev || !s_i2c_mux ||
        xSemaphoreTake(s_i2c_mux, pdMS_TO_TICKS(200)) != pdTRUE) {
        return -1;
    }
    uint8_t val = 0;
    s_i2c_busy = 1;
    s_i2c_reads++;
    const esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, &val, 1, 100);
    s_i2c_busy = 0;
    xSemaphoreGive(s_i2c_mux);
    if (err != ESP_OK) {
        return -1;
    }
    return val;
}

static esp_err_t ip5306_write_reg(uint8_t reg, uint8_t val)
{
    if (!s_dev || !s_i2c_mux ||
        xSemaphoreTake(s_i2c_mux, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t buf[2] = {reg, val};
    const esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
    xSemaphoreGive(s_i2c_mux);
    return err;
}

int ip5306_ctl0(void)
{
    return s_ctl0;
}

int ip5306_boost_enabled(void)
{
    return s_ctl0 < 0 ? -1 : ((s_ctl0 >> 5) & 1);
}

int ip5306_boost_keep_on(void)
{
    return s_ctl0 < 0 ? -1 : ((s_ctl0 >> 1) & 1);
}

esp_err_t ip5306_boost_hold(uint8_t *before, uint8_t *after)
{
    const esp_err_t err = ip5306_init();
    if (err != ESP_OK) {
        return err;
    }
    const int b = ip5306_read_reg(CFG_IP5306_REG_CTL0);
    if (b >= 0) {
        s_ctl0 = b;
    }
    if (before) {
        *before = (uint8_t)(b < 0 ? 0 : b);
    }
    if (ip5306_keep_on(true) != ESP_OK) {
        return ESP_FAIL;
    }
    const int a = ip5306_read_reg(CFG_IP5306_REG_CTL0);
    if (a >= 0) {
        s_ctl0 = a;
    }
    if (after) {
        *after = (uint8_t)(a < 0 ? 0 : a);
    }
    return a < 0 ? ESP_FAIL : ESP_OK;
}

esp_err_t ip5306_keep_on(bool on)
{
    /* SYS_CTL0 (0x00): бит 1 — «повышение, удержание включения». 0x37 повторяет штатный
     * скетч LilyGO, который используется во всех примерах T-Call. */
    return ip5306_write_reg(CFG_IP5306_REG_CTL0, on ? 0x37 : 0x35);
}

/* Выключает плату. У IP5306 нет отдельного регистра «выключения»: значение 0x35,
 * которое LilyGO пишет в setPowerBoostKeepOn(false), сбрасывает бит удержания включения, и как
 * только ESP32 уходит в глубокий сон, детектор малой нагрузки отключает boost
 * (примерно через 32 с). Кнопка KEY (подключена к KEY IP5306 и EN ESP32) пробуждает её. */
esp_err_t ip5306_power_off(void)
{
    const esp_err_t err = ip5306_write_reg(CFG_IP5306_REG_CTL0, 0x35);
    s_ctl0 = 0x35;
    ESP_LOGW(TAG, "power off request: SYS_CTL0 0x35 (keep-on off) (%s)", esp_err_to_name(err));
    return err;
}

/* Снова включает boost, если запись выключения не отключила плату. */
esp_err_t ip5306_power_restore(void)
{
    const esp_err_t err = ip5306_write_reg(CFG_IP5306_REG_CTL0, 0x37);
    s_ctl0 = 0x37;
    return err;
}

/* 1 = питание USB подключено, 0 = питание от батареи, -1 = ошибка I2C.
 * Бит 3 регистра 0x70 — «зарядка», бит 3 регистра 0x71 — «заряд завершён»:
 * полностью заряженная батарея при подключённом USB сообщает только второй. */
int ip5306_usb_present(void)
{
    const int a = ip5306_read_reg(0x70);
    const int b = ip5306_read_reg(0x71);
    if (a < 0 && b < 0) {
        return -1;
    }
    const bool charging = a > 0 && ((a >> 3) & 1);
    const bool full = b > 0 && ((b >> 3) & 1);
    return (charging || full) ? 1 : 0;
}

int ip5306_battery_level(void){
    const int v = ip5306_read_reg(CFG_IP5306_REG_LEVEL);
    if (v < 0) {
        return -1;
    }
    /* В битах 3:0 находится уровень 0..4 у IP5306. */
    return v & 0x0F;
}

esp_err_t ip5306_init(void)
{
    if (!s_i2c_mux) {
        s_i2c_mux = xSemaphoreCreateMutex();
    }
    if (!s_mark_reported) {
        s_mark_reported = true;
        if (s_i2c_magic != I2C_MARK_MAGIC) {
            /* Холодная загрузка: память RTC содержит мусор, не доверяем ей. */
            s_i2c_magic = I2C_MARK_MAGIC;
            s_i2c_busy = 0;
            s_i2c_reads = 0;
        } else {
            ESP_LOGW(TAG, "prev-boot I2C mark: busy=%u reads=%u%s",
                     (unsigned)s_i2c_busy, (unsigned)s_i2c_reads,
                     s_i2c_busy ? "  <-- reset happened inside an IP5306 read" : "");
        }
        s_i2c_busy = 0;
        s_i2c_reads = 0;
    }
    if (s_bus) {
        return ESP_OK;
    }
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = CFG_IP5306_I2C_PORT,
        .sda_io_num = CFG_IP5306_SDA_GPIO,
        .scl_io_num = CFG_IP5306_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2c bus: %s", esp_err_to_name(err));
        s_bus = NULL;
        return err;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = CFG_IP5306_ADDR,
        .scl_speed_hz = 100000,
        /* В IDF 5.5 после события NACK i2c_master бесконечно ждёт опустошения
         * очереди команд (i2c_ll_is_bus_busy) и игнорирует timeout. IP5306
         * иногда не подтверждает чтение при шуме/просадке питания — из-за
         * этого httpd завис на /api/gpio (стек power_ip5306.c:42). Без
         * проверки ACK NACK-событие не возникает; транзакция ограничена
         * scl_wait_us и 100 мс в transmit_receive, а общий мьютекс не даёт
         * одной задаче заблокировать остальные дольше 200 мс. */
        .scl_wait_us = 10000,
        .flags.disable_ack_check = true,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "add device: %s", esp_err_to_name(err));
        s_dev = NULL;
        return err;
    }

    const int ctl = ip5306_read_reg(CFG_IP5306_REG_CTL0);
    if (ctl < 0) {
        ESP_LOGW(TAG, "no IP5306 at 0x%02X on SDA=%d SCL=%d", CFG_IP5306_ADDR,
                 CFG_IP5306_SDA_GPIO, CFG_IP5306_SCL_GPIO);
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        s_present = false;
        return ESP_ERR_NOT_FOUND;
    }
    s_present = true;

    /* ПРИМЕЧАНИЕ: запись удержания включения намеренно отключена, см. main.c. */
    err = ESP_OK;
    const int level = ip5306_battery_level();
    /* Дамп регистров: 0x70 зарядка/статус, 0x71 кнопка, 0x77/0x78 уровень батареи.
     * Без аккумулятора чип сообщает 0, и питание SIM800L остаётся мёртвым, поэтому
     * на эти четыре байта стоит смотреть в первую очередь при «молчащем» модеме. */
    ESP_LOGI(TAG, "IP5306 found: SYS_CTL0=0x%02X, keep-on %s, level %d, regs 70=%d 71=%d 77=%d 78=%d",
             ctl, err == ESP_OK ? "set" : "failed", level,
             ip5306_read_reg(0x70), ip5306_read_reg(0x71), ip5306_read_reg(0x77),
             ip5306_read_reg(0x78));
    return ESP_OK;
}

bool ip5306_present(void)
{
    return s_present;
}
