
#include "http_server.h"
#include "fan_telemetry.h"

#include "cmsis_os.h"
#include "lwip/api.h"
#include "lwip/err.h"

#include <stdio.h>
#include <string.h>
#include <stddef.h>

/* =========================================================
 * HTML DASHBOARD
 * ========================================================= */

static const char webpage[] =
"<!DOCTYPE html>"
"<html lang='en'>"
"<head>"
"<meta charset='UTF-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Mac Pro Fan Controller</title>"
"<style>"
"body{background:#0f172a;color:#f8fafc;font-family:Arial,"
"Helvetica,sans-serif;margin:0;padding:30px 15px}"
".container{max-width:800px;margin:auto}"
"h1{color:#60a5fa;margin-bottom:6px}"
".subtitle{color:#94a3b8;margin-top:0}"
".status{padding:12px;background:#1e293b;border-radius:10px;"
"margin:24px 0}"
".online{color:#4ade80}"
".offline{color:#f87171}"
".grid{display:grid;grid-template-columns:repeat(2,1fr);gap:15px}"
".card{background:#1e293b;border-radius:14px;padding:24px}"
".label{color:#94a3b8;font-size:14px}"
".value{font-size:36px;font-weight:bold;margin-top:12px}"
".unit{font-size:15px;color:#94a3b8}"
".footer{margin-top:25px;color:#94a3b8;font-size:13px}"
"@media(max-width:500px){.grid{grid-template-columns:1fr}}"
"</style>"
"</head>"
"<body>"

"<div class='container'>"

"<h1>Mac Pro Fan Controller</h1>"
"<p class='subtitle'>STM32F767ZI | Ethernet Dashboard</p>"

"<div class='status'>"
"Fan 1: <span id='connection' class='offline'>Connecting...</span>"
"</div>"

"<div class='grid'>"

"<div class='card'>"
"<div class='label'>Fan Speed</div>"
"<div class='value'><span id='rpm'>--</span>"
"<span class='unit'>RPM</span></div>"
"</div>"

"<div class='card'>"
"<div class='label'>Control Voltage</div>"
"<div class='value'><span id='voltage'>--</span>"
"<span class='unit'>V</span></div>"
"</div>"

"<div class='card'>"
"<div class='label'>PWM Duty</div>"
"<div class='value'><span id='pwm'>--</span>"
"<span class='unit'>%</span></div>"
"</div>"

"<div class='card'>"
"<div class='label'>Raw ADC</div>"
"<div class='value'><span id='adc'>--</span></div>"
"</div>"

"</div>"

"<div class='footer'>"
"ATtiny Status: <span id='status'>--</span>"
" | Updates every 500 ms"
"</div>"

"</div>"

"<script>"
"let busy=false;"

"async function updateFan(){"
"if(busy)return;"
"busy=true;"

"try{"
"const r=await fetch('/api/fan',{cache:'no-store'});"
"if(!r.ok)throw Error('HTTP '+r.status);"

"const d=await r.json();"
"const c=document.getElementById('connection');"

"c.textContent=d.connected?'Connected':'I2C Disconnected';"
"c.className=d.connected?'online':'offline';"

"document.getElementById('rpm').textContent="
"d.connected?d.rpm:'--';"

"document.getElementById('voltage').textContent="
"d.connected?(d.voltageMV/1000).toFixed(3):'--';"

"document.getElementById('pwm').textContent="
"d.connected?d.pwmDuty:'--';"

"document.getElementById('adc').textContent="
"d.connected?d.adcRaw:'--';"

"document.getElementById('status').textContent="
"d.connected?d.status:'--';"

"}catch(e){"
"const c=document.getElementById('connection');"
"c.textContent='HTTP Disconnected';"
"c.className='offline';"
"}finally{busy=false;}"
"}"

"updateFan();"
"setInterval(updateFan,500);"

"</script>"
"</body>"
"</html>";

/* =========================================================
 * HTTP ERROR RESPONSES
 * ========================================================= */

static const char notFound[] =
    "HTTP/1.1 404 Not Found\r\n"
    "Content-Length: 0\r\n"
    "Connection: close\r\n"
    "\r\n";

static const char serverError[] =
    "HTTP/1.1 503 Service Unavailable\r\n"
    "Content-Length: 0\r\n"
    "Connection: close\r\n"
    "\r\n";

/* =========================================================
 * DEBUG VARIABLES
 * ========================================================= */

volatile err_t httpLastWriteError = ERR_OK;
volatile unsigned int httpChunksSent = 0;
volatile unsigned int httpBodyBytesSent = 0;

/* =========================================================
 * SEND HTTP RESPONSE
 * Uses 512-byte chunks
 * ========================================================= */

static void HTTP_Send(struct netconn *client,
                      const char *contentType,
                      const char *body,
                      size_t bodyLength)
{
    char header[192];

    int headerLength = snprintf(
        header,
        sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %u\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "\r\n",
        contentType,
        (unsigned)bodyLength
    );

    if (headerLength <= 0 ||
        headerLength >= (int)sizeof(header))
    {
        return;
    }

    httpLastWriteError = ERR_OK;
    httpChunksSent = 0;
    httpBodyBytesSent = 0;

    /* Send HTTP headers */
    err_t result = netconn_write(
        client,
        header,
        (size_t)headerLength,
        NETCONN_COPY
    );

    httpLastWriteError = result;

    if (result != ERR_OK)
    {
        return;
    }

    /* Send HTML or JSON in 512-byte chunks */
    size_t remaining = bodyLength;
    const char *ptr = body;

    while (remaining > 0)
    {
        size_t chunkSize =
            (remaining > 512U) ? 512U : remaining;

        httpLastWriteError = netconn_write(
            client,
            ptr,
            chunkSize,
            NETCONN_COPY
        );

        if (httpLastWriteError != ERR_OK)
        {
            return;
        }

        httpChunksSent++;
        httpBodyBytesSent += (unsigned int)chunkSize;

        ptr += chunkSize;
        remaining -= chunkSize;
    }
}

/* =========================================================
 * HTTP SERVER TASK
 * ========================================================= */

static void HTTP_Server_Task(void const *argument)
{
    (void)argument;

    struct netconn *listener;
    struct netconn *client;
    struct netbuf *request;

    listener = netconn_new(NETCONN_TCP);

    if (listener == NULL)
    {
        osThreadTerminate(osThreadGetId());
        return;
    }

    if (netconn_bind(listener, IP_ADDR_ANY, 80) != ERR_OK)
    {
        netconn_delete(listener);
        osThreadTerminate(osThreadGetId());
        return;
    }

    if (netconn_listen(listener) != ERR_OK)
    {
        netconn_delete(listener);
        osThreadTerminate(osThreadGetId());
        return;
    }

    for (;;)
    {
        client = NULL;

        if (netconn_accept(listener, &client) != ERR_OK ||
            client == NULL)
        {
            continue;
        }

        request = NULL;

        if (netconn_recv(client, &request) == ERR_OK &&
            request != NULL)
        {
            void *data = NULL;
            u16_t length = 0;

            netbuf_data(request, &data, &length);

            /* -----------------------------------------
             * API: GET /api/fan
             * ----------------------------------------- */

            if (data != NULL &&
                length >= 13 &&
                memcmp(data, "GET /api/fan ", 13) == 0)
            {
                char json[192];

                int jsonLength =
                    Fan_GetTelemetryJSON(
                        json,
                        sizeof(json)
                    );

                if (jsonLength >= 0)
                {
                    HTTP_Send(
                        client,
                        "application/json",
                        json,
                        (size_t)jsonLength
                    );
                }
                else
                {
                    netconn_write(
                        client,
                        serverError,
                        sizeof(serverError) - 1,
                        NETCONN_COPY
                    );
                }
            }

            /* -----------------------------------------
             * HOMEPAGE: GET /
             * ----------------------------------------- */

            else if (data != NULL &&
                     length >= 6 &&
                     memcmp(data, "GET / ", 6) == 0)
            {
                HTTP_Send(
                    client,
                    "text/html; charset=utf-8",
                    webpage,
                    sizeof(webpage) - 1
                );
            }

            /* -----------------------------------------
             * UNKNOWN ROUTE: 404
             * ----------------------------------------- */

            else
            {
                netconn_write(
                    client,
                    notFound,
                    sizeof(notFound) - 1,
                    NETCONN_COPY
                );
            }

            netbuf_delete(request);
        }

        /* Close the completed TCP connection */
        netconn_close(client);
        netconn_delete(client);
    }
}

/* =========================================================
 * START HTTP SERVER
 * Called from StartDefaultTask() in main.c
 * ========================================================= */

void HTTP_Server_Start(void)
{
    osThreadDef(
        HttpServer,
        HTTP_Server_Task,
        osPriorityNormal,
        0,
        2048
    );

    osThreadId httpTask =
        osThreadCreate(osThread(HttpServer), NULL);

    if (httpTask == NULL)
    {
        /* Task creation failed; do not halt Ethernet */
        return;
    }
}
