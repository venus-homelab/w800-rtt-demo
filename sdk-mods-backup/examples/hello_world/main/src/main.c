#define LOG_TAG "test"
#include "wm_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void test_task(void *parameters)
{
    while (1) {
        wm_log_info("hello world.");

        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    vTaskDelete(NULL);
}

/* SDK startup/异常遗留符号空实现（同 v25-rMAC main.c） */
void bt_mark(char c) { (void)c; }
void bt_hex(unsigned int v) { (void)v; }
volatile unsigned int rt_interrupt_from_thread = 0;
volatile unsigned int rt_interrupt_to_thread = 0;
volatile unsigned int rt_thread_switch_interrupt_flag = 0;
volatile unsigned int bt_f_tspend = 0;
volatile unsigned int bt_f_switch = 0;
void bt_dump_flags(void) { }

int main(void)
{
    xTaskCreate(test_task, "test", 512, NULL, 5, NULL);

    return 0;
}
