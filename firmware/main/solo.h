/*
 * Modo solo: gravação em loop no cartão microSD da placa Sense, sem o uConsole.
 * Descrição completa em solo.c.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

#define PKT_FILE 7          /* pedaço de um ficheiro do cartão: u32 offset + dados */

/* Monta o cartão (se houver) e lê a configuração da NVS. temp_fn: temperatura do chip (°C), ou NULL. */
esp_err_t solo_init(bool (*temp_fn)(float *));
/* Tarefa que decide quando gravar e captura os quadros (core 1, com a câmera). */
void solo_task(void *arg);

/* O host falou connosco: pára uma gravação solo (exceto o teste pedido pelo host) e espera que feche. */
void solo_host_active(void);
bool solo_recording(void);

/* Bloco de som do microfone (já com ganho); t_ms = hora de captura do 1.º sample. */
bool solo_audio_wanted(void);
void solo_audio(const int16_t *pcm, size_t bytes, uint32_t t_ms);

/* Comandos do host (ver main.c). Devolvem 0 ou um código negativo. */
void solo_info_json(cJSON *o);             /* configuração e estado (vai no hello/info) */
int solo_set(const cJSON *req);            /* {"cmd":"solo", on, size, fps, quality, mic, gain, minutes, test} */
int solo_sd_json(cJSON *o);                /* cartão: montado, espaço, lista de segmentos */
int solo_send_file(const char *name, uint32_t off, uint32_t len, uint32_t *size, uint32_t *sent);
int solo_remove(const cJSON *req, int *count);
int solo_format(void);
