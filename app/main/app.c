#include <stdio.h>
#include "freertos/idf_additions.h"
#include "freertos/projdefs.h"

void app_main(void)
{
    while (1) {
        printf("Hello World\n");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
