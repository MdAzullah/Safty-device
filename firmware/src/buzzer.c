#include "buzzer.h"

#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "pins_config.h"

static const char *TAG = "BUZZER";

#define BUZZER_TASK_STACK 2048
// Above the cloud/modem tasks so rhythms stay even; the task only toggles
// an output and sleeps.
#define BUZZER_TASK_PRIORITY 6
#define BUZZER_QUEUE_LEN 6
#define BUZZER_STOP_REQUEST (-1)

#define BUZZER_LEDC_MODE LEDC_LOW_SPEED_MODE
#define BUZZER_LEDC_TIMER LEDC_TIMER_0
#define BUZZER_LEDC_CHANNEL LEDC_CHANNEL_0
#define BUZZER_LEDC_RES LEDC_TIMER_10_BIT
#define BUZZER_LEDC_HALF_DUTY 512

// =========================================================
// PATTERNS
// Each step sounds for on_ms, then is silent for off_ms. hz only matters
// for a passive buzzer (0 = BUZZER_TONE_HZ). Steps from repeat_from to the
// end loop until the pattern is replaced or stopped (-1 = play once).
// =========================================================

typedef struct
{
    uint16_t on_ms;
    uint16_t off_ms;
    uint16_t hz;
} buzzer_step_t;

typedef struct
{
    const buzzer_step_t *steps;
    uint8_t count;
    int8_t repeat_from;
    uint8_t priority;       // 1 = SOS, 0 = status
} buzzer_pattern_def_t;

static const buzzer_step_t STEPS_BOOT[] = {{100, 0, 0}};
static const buzzer_step_t STEPS_ONLINE[] = {{60, 80, 2300}, {60, 0, 3100}};
static const buzzer_step_t STEPS_WIFI_LOST[] = {{450, 0, 1800}};
static const buzzer_step_t STEPS_GPS_FIX[] = {{50, 70, 0}, {50, 70, 0}, {50, 0, 0}};
static const buzzer_step_t STEPS_MODEM_ERROR[] = {{400, 200, 1600}, {400, 0, 1600}};
static const buzzer_step_t STEPS_GEOFENCE_EXIT[] = {
    {80, 80, 3000}, {80, 300, 3000}, {80, 80, 3000}, {80, 0, 3000}};
static const buzzer_step_t STEPS_LOW_BATTERY[] = {{120, 120, 2000}, {120, 120, 1600}, {600, 0, 1200}};
static const buzzer_step_t STEPS_SOS_ALERTING[] = {
    {600, 250, 0},                      // press accepted
    {150, 100, 3000}, {150, 700, 3000}  // repeats until answered
};
static const buzzer_step_t STEPS_CALL_ANSWERED[] = {{300, 0, 2200}};
static const buzzer_step_t STEPS_CALL_ENDED[] = {{200, 100, 3000}, {200, 100, 2400}, {400, 0, 1800}};
static const buzzer_step_t STEPS_CALL_FAILED[] = {{700, 300, 1500}, {700, 300, 1500}, {700, 0, 1500}};

#define PATTERN(steps, repeat_from, priority) \
    {steps, sizeof(steps) / sizeof(steps[0]), repeat_from, priority}

static const buzzer_pattern_def_t PATTERNS[BUZZER_PATTERN_COUNT] = {
    [BUZZER_BOOT] = PATTERN(STEPS_BOOT, -1, 0),
    [BUZZER_ONLINE] = PATTERN(STEPS_ONLINE, -1, 0),
    [BUZZER_WIFI_LOST] = PATTERN(STEPS_WIFI_LOST, -1, 0),
    [BUZZER_GPS_FIX] = PATTERN(STEPS_GPS_FIX, -1, 0),
    [BUZZER_MODEM_ERROR] = PATTERN(STEPS_MODEM_ERROR, -1, 0),
    [BUZZER_GEOFENCE_EXIT] = PATTERN(STEPS_GEOFENCE_EXIT, -1, 0),
    [BUZZER_LOW_BATTERY] = PATTERN(STEPS_LOW_BATTERY, -1, 0),
    [BUZZER_SOS_ALERTING] = PATTERN(STEPS_SOS_ALERTING, 1, 1),
    [BUZZER_CALL_ANSWERED] = PATTERN(STEPS_CALL_ANSWERED, -1, 1),
    [BUZZER_CALL_ENDED] = PATTERN(STEPS_CALL_ENDED, -1, 1),
    [BUZZER_CALL_FAILED] = PATTERN(STEPS_CALL_FAILED, -1, 1),
};

static QueueHandle_t s_queue = NULL;

// =========================================================
// OUTPUT
// =========================================================

static void output(bool on, uint16_t hz)
{
#if BUZZER_PASSIVE
    if (on)
    {
        ledc_set_freq(BUZZER_LEDC_MODE, BUZZER_LEDC_TIMER, hz ? hz : BUZZER_TONE_HZ);
    }
    ledc_set_duty(BUZZER_LEDC_MODE, BUZZER_LEDC_CHANNEL, on ? BUZZER_LEDC_HALF_DUTY : 0);
    ledc_update_duty(BUZZER_LEDC_MODE, BUZZER_LEDC_CHANNEL);
#else
    (void)hz;
    gpio_set_level(BUZZER_PIN, on ? 1 : 0);
#endif
}

static void output_init(void)
{
#if BUZZER_PASSIVE
    ledc_timer_config_t timer = {
        .speed_mode = BUZZER_LEDC_MODE,
        .duty_resolution = BUZZER_LEDC_RES,
        .timer_num = BUZZER_LEDC_TIMER,
        .freq_hz = BUZZER_TONE_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t channel = {
        .gpio_num = BUZZER_PIN,
        .speed_mode = BUZZER_LEDC_MODE,
        .channel = BUZZER_LEDC_CHANNEL,
        .timer_sel = BUZZER_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&channel));
#else
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BUZZER_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
#endif
    output(false, 0);
}

// =========================================================
// TASK
// =========================================================

static void buzzer_task(void *arg)
{
    (void)arg;

    const buzzer_pattern_def_t *current = NULL;
    int step = 0;
    bool sounding = false;
    TickType_t next_change = 0;

    while (1)
    {
        TickType_t wait = portMAX_DELAY;
        if (current != NULL)
        {
            TickType_t now = xTaskGetTickCount();
            wait = (next_change > now) ? next_change - now : 0;
        }

        int request;
        if (xQueueReceive(s_queue, &request, wait) == pdTRUE)
        {
            if (request == BUZZER_STOP_REQUEST)
            {
                current = NULL;
                output(false, 0);
                continue;
            }

            const buzzer_pattern_def_t *def = &PATTERNS[request];
            if (current != NULL && current->priority > def->priority)
            {
                continue; // a status beep never interrupts an SOS sound
            }

            current = def;
            step = 0;
            sounding = true;
            output(true, current->steps[0].hz);
            next_change = xTaskGetTickCount() + pdMS_TO_TICKS(current->steps[0].on_ms);
            continue;
        }

        if (current == NULL)
            continue;

        // Time for the next phase of the current pattern.
        const buzzer_step_t *s = &current->steps[step];
        if (sounding && s->off_ms > 0)
        {
            sounding = false;
            output(false, 0);
            next_change += pdMS_TO_TICKS(s->off_ms);
            continue;
        }

        step++;
        if (step >= current->count)
        {
            if (current->repeat_from < 0)
            {
                current = NULL;
                output(false, 0);
                continue;
            }
            step = current->repeat_from;
        }

        sounding = true;
        output(true, current->steps[step].hz);
        next_change = xTaskGetTickCount() + pdMS_TO_TICKS(current->steps[step].on_ms);
    }
}

// =========================================================
// PUBLIC API
// =========================================================

void buzzer_init(void)
{
    if (s_queue != NULL)
        return;

    output_init();

    s_queue = xQueueCreate(BUZZER_QUEUE_LEN, sizeof(int));
    xTaskCreate(buzzer_task, "buzzer_task", BUZZER_TASK_STACK, NULL, BUZZER_TASK_PRIORITY, NULL);

    ESP_LOGI(TAG, "Buzzer on GPIO %d (%s)", BUZZER_PIN, BUZZER_PASSIVE ? "passive, PWM tone" : "active");
}

void buzzer_play(buzzer_pattern_t pattern)
{
    if (s_queue == NULL || pattern < 0 || pattern >= BUZZER_PATTERN_COUNT)
        return;

#if SOS_SILENT
    if (PATTERNS[pattern].priority > 0)
        return;
#endif

    int request = (int)pattern;
    xQueueSend(s_queue, &request, 0);
}

void buzzer_stop(void)
{
    if (s_queue == NULL)
        return;

    int request = BUZZER_STOP_REQUEST;
    xQueueSend(s_queue, &request, 0);
}
