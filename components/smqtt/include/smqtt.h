#pragma once

#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "esp_event.h"
#include "esp_netif.h"
#include "protocol_examples_common.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#include "lwip/sockets.h"
#include "lwip/dns.h"
#include "lwip/netdb.h"

#include "esp_log.h"
#include "mqtt_client.h"

#include "base_device.h"

extern char macStr[18];
extern volatile bool smqtt_connected;


void mqtt_app_start(void);
void mqtt_app_stop(void);
// Stop the client and worker. Do not call from the worker or another stop waiter.
esp_err_t smqtt_stop_and_wait(uint32_t timeout_ms);
