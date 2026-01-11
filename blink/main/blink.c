#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"

#define BLINK_GPIO GPIO_NUM_2

void app_main(void)
{
    // Configure GPIO2 as output
    gpio_set_direction(BLINK_GPIO, GPIO_MODE_OUTPUT);
    
    printf("Starting blink on GPIO %d\n", BLINK_GPIO);
    
    while (true) {
        // Turn LED on
        gpio_set_level(BLINK_GPIO, 1);
        printf("LED ON\n");
        vTaskDelay(pdMS_TO_TICKS(500));
        
        // Turn LED off
        gpio_set_level(BLINK_GPIO, 0);
        printf("LED OFF\n");
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
