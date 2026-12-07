/*
 * solo.c: modo solo, gravação em loop no cartão microSD da placa Sense, sem o uConsole.
 *
 * Com o modo solo ligado e a câmara num carregador ou powerbank (nenhum host USB: não chegam
 * pacotes SOF durante 2 s), grava vídeo (JPEG) e som (PCM 16 kHz) em segmentos de 1 minuto
 * em /sdcard/camdeck/sSSSSS_NNNNN.cdk (S = sessão, uma por arranque da gravação; N = minuto).
 * Antes de abrir cada segmento apaga os mais antigos, para ficarem só os últimos N minutos e
 * nunca encher o cartão. Assim que um host USB aparece (o uConsole), pára e fecha o segmento;
 * o camd lista, transfere e apaga os ficheiros com os comandos "sd", "sd_get" e "sd_rm".
 *
 * Formato dos segmentos: os mesmos pacotes da USB (cabeçalho de 20 bytes com CRC, link.h),
 * um atrás do outro. Primeiro um PKT_JSON com os metadados, depois PKT_JPEG e PKT_AUDIO com a
 * hora da captura (ms desde o arranque). O fim da gravação é quase sempre um corte de energia:
 * os dados são sincronizados no cartão a cada 2 s e o host deita fora o último pacote
 * incompleto (confere o CRC).
 *
 * Tarefas: solo_task (core 1) decide quando gravar e copia os quadros para um buffer circular
 * de 2 MB na PSRAM; o microfone junta lá os blocos de som; writer_task (core 0) esvazia o
 * buffer para o cartão em blocos de 32 KB (RAM interna com DMA: o SPI escreve vários setores
 * de cada vez). Um atraso do cartão não faz perder som: quando o buffer aperta, perdem-se
 * quadros de vídeo primeiro.
 *
 * Cartão em modo SD nativo de 1 bit (não SPI): CLK GPIO7, D0 GPIO8, CMD GPIO9. O GPIO21 (o CS
 * em SPI, que é também o LED amarelo do XIAO, aceso em nível baixo) fica sempre em nível alto:
 * assim o cartão não entra em modo SPI e o LED não pisca durante a gravação (vigilância).
 * O LED só acende de propósito ao começar uma gravação sozinha: 3 s fixo = a gravar,
 * 3 piscas rápidos = sem cartão. Depois fica apagado.
 */
#include "solo.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/ringbuf.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "nvs.h"
#include "cam.h"
#include "mic.h"
#include "link.h"

static const char *TAG = "solo";

#define MOUNT          "/sdcard"
#define DIR_PATH       MOUNT "/camdeck"
#define PIN_CLK        7
#define PIN_D0         8
#define PIN_CMD        9
#define PIN_LED        21               /* LED amarelo (aceso em nível baixo) = D3/CS do cartão */
#define SD_FREQ_KHZ    SDMMC_FREQ_DEFAULT
#define SEG_MS         60000            /* um segmento por minuto */
#define NO_HOST_MS     2000             /* sem SOF durante isto = sem uConsole */
#define SYNC_MS        2000             /* dados no cartão a cada 2 s (o que se perde num corte) */
#define RB_SIZE        (2 * 1024 * 1024)
#define AUDIO_RESERVE  (96 * 1024)      /* espaço do buffer guardado para o som */
#define STAGE_SIZE     (32 * 1024)
#define XFER_CHUNK     16384
#define MAX_FILES      2000
#define NAME_LEN       24
#define MIN_FREE       (64ULL * 1024 * 1024)
#define MOUNT_RETRY_US (10 * 1000000LL)
#define WARM_C         75.0f            /* acima: metade dos quadros/s */
#define HOT_C          85.0f            /* acima: só som, até arrefecer */
#define COOL_C         72.0f
#define T_END          0x7F             /* item interno do buffer: fim da sessão */

typedef struct {
    uint8_t ver;
    uint8_t on, mic, gain, quality, fps;
    uint16_t minutes;
    char size[10];
} solo_cfg_t;

#define CFG_VER 1
static solo_cfg_t s_cfg = { .ver = CFG_VER, .on = 0, .mic = 1, .gain = 4, .quality = 12, .fps = 8,
                            .minutes = 40, .size = "HD" };
static solo_cfg_t s_act;                /* configuração da sessão em curso */

static SemaphoreHandle_t s_lock;        /* cartão: montar, listar, apagar, abrir segmentos */
static sdmmc_card_t *s_card;
static volatile bool s_mounted;
static bool s_spi_bus;
static bool s_spi_mode;                 /* recurso: cartão preso em SPI (LED pisca) */
static char s_err[80];
static bool (*s_temp_fn)(float *);
static float s_temp;
static int s_heat;                      /* 0 normal, 1 morno, 2 quente */

static RingbufHandle_t s_rb;
static SemaphoreHandle_t s_closed;      /* o escritor fechou a sessão */
static volatile bool s_rec;             /* sessão em curso */
static volatile bool s_wr_failed;       /* erro de escrita: pára até voltar a montar */
static volatile int64_t s_force_until;  /* teste pedido pelo host (µs de esp_timer) */
static volatile int s_busy;             /* transferência ou limpeza do host em curso */
static int s_saved_gain;
static uint16_t s_seq;
static portMUX_TYPE s_seq_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_w, s_h;

/* escritor */
static int s_fd = -1;
static uint8_t *s_stage;
static size_t s_stage_n;
static uint32_t s_session, s_seg, s_max_session, s_seg_t0;
static uint64_t s_seg_bytes, s_last_seg_bytes;

/* estatísticas da sessão (a atual ou a última) */
static volatile uint32_t s_frames, s_drops, s_adrops;
static volatile uint64_t s_written;
static volatile uint32_t s_rec_started_s;

/* ── configuração na NVS ───────────────────────────────────────────────── */
static void cfg_load(void)
{
    nvs_handle_t h;
    if (nvs_open("solo", NVS_READONLY, &h) != ESP_OK) return;
    solo_cfg_t c;
    size_t n = sizeof c;
    if (nvs_get_blob(h, "cfg", &c, &n) == ESP_OK && n == sizeof c && c.ver == CFG_VER) {
        c.size[sizeof c.size - 1] = 0;
        s_cfg = c;
    }
    nvs_close(h);
}

static void cfg_save(void)
{
    nvs_handle_t h;
    if (nvs_open("solo", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "cfg", &s_cfg, sizeof s_cfg);
    nvs_commit(h);
    nvs_close(h);
}

/* ── cartão ─────────────────────────────────────────────────────────────── */
static bool seg_name_ok(const char *n, uint32_t *ses, uint32_t *seg)
{
    unsigned a, b;
    char tail[8];
    if (strlen(n) != 16 || sscanf(n, "s%5u_%5u.%3s", &a, &b, tail) != 3 || strcmp(tail, "cdk")) return false;
    if (ses) *ses = a;
    if (seg) *seg = b;
    return true;
}

static int cmp_names(const void *a, const void *b) { return strcmp(a, b); }

/* Segmentos do cartão por ordem (= cronológica). Devolve quantos; *out na PSRAM, libertar com free. */
static int list_segs(char (**out)[NAME_LEN])
{
    *out = NULL;
    DIR *d = opendir(DIR_PATH);
    if (!d) return 0;
    char (*names)[NAME_LEN] = heap_caps_malloc(MAX_FILES * NAME_LEN, MALLOC_CAP_SPIRAM);
    if (!names) { closedir(d); return 0; }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < MAX_FILES)
        if (seg_name_ok(e->d_name, NULL, NULL)) strlcpy(names[n++], e->d_name, NAME_LEN);
    closedir(d);
    qsort(names, n, NAME_LEN, cmp_names);
    *out = names;
    return n;
}

static uint64_t sd_free(void)
{
    uint64_t total = 0, free_b = 0;
    if (esp_vfs_fat_info(MOUNT, &total, &free_b) != ESP_OK) return 0;
    return free_b;
}

static esp_err_t sd_mount(bool format)
{
    if (s_mounted) return ESP_OK;
    gpio_set_level(PIN_LED, 1);                 /* D3 alto: modo SD (não SPI), LED apagado */
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SD_FREQ_KHZ;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = PIN_CLK;
    slot.cmd = PIN_CMD;
    slot.d0 = PIN_D0;
    slot.d1 = slot.d2 = slot.d3 = GPIO_NUM_NC;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_sdmmc_mount_config_t mc = {
        .format_if_mount_failed = format,
        .max_files = 4,
        .allocation_unit_size = 32 * 1024,
    };
    esp_err_t err = esp_vfs_fat_sdmmc_mount(MOUNT, &host, &slot, &mc, &s_card);
    s_spi_mode = false;
    if (err == ESP_ERR_TIMEOUT) {
        /* Um cartão que já esteve em modo SPI (firmware antigo, reinício sem cortar a energia)
         * só sai dele quando perde a alimentação: nesse caso usa-se SPI até lá. */
        if (!s_spi_bus) {
            spi_bus_config_t bus = {
                .mosi_io_num = PIN_CMD, .miso_io_num = PIN_D0, .sclk_io_num = PIN_CLK,
                .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = STAGE_SIZE,
            };
            esp_err_t e = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
            s_spi_bus = e == ESP_OK || e == ESP_ERR_INVALID_STATE;
        }
        if (s_spi_bus) {
            sdmmc_host_t sh = SDSPI_HOST_DEFAULT();
            sh.slot = SPI2_HOST;
            sh.max_freq_khz = 20000;
            sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
            dev.gpio_cs = PIN_LED;
            dev.host_id = SPI2_HOST;
            err = esp_vfs_fat_sdspi_mount(MOUNT, &sh, &dev, &mc, &s_card);
            if (err == ESP_OK) {
                s_spi_mode = true;
                ESP_LOGW(TAG, "cartão em modo SPI até cortar a energia (o LED pisca ao escrever)");
            }
        }
    }
    if (err != ESP_OK) {
        s_card = NULL;
        if (err == ESP_FAIL) snprintf(s_err, sizeof s_err, "cartão sem sistema de ficheiros FAT (formatar)");
        else snprintf(s_err, sizeof s_err, "sem cartão microSD");
        return err;
    }
    mkdir(DIR_PATH, 0755);
    s_mounted = true;
    s_err[0] = 0;
    s_wr_failed = false;
    char (*names)[NAME_LEN];
    int n = list_segs(&names);
    s_max_session = 0;
    for (int i = 0; i < n; i++) {
        uint32_t ses;
        if (seg_name_ok(names[i], &ses, NULL) && ses > s_max_session) s_max_session = ses;
    }
    free(names);
    ESP_LOGI(TAG, "cartão %s: %.1f GB, %d segmentos", s_card->cid.name,
             (double)s_card->csd.capacity * s_card->csd.sector_size / 1e9, n);
    return ESP_OK;
}

static void sd_unmount(void)
{
    if (!s_mounted) return;
    esp_vfs_fat_sdcard_unmount(MOUNT, s_card);
    s_card = NULL;
    s_mounted = false;
}

/* Apaga os segmentos mais antigos até sobrarem `keep` e haver min_free bytes livres. */
static void prune(int keep, uint64_t min_free)
{
    char (*names)[NAME_LEN];
    int n = list_segs(&names);
    uint64_t free_b = sd_free();
    char path[64];
    for (int i = 0; i < n && (n - i > keep || free_b < min_free); i++) {
        snprintf(path, sizeof path, DIR_PATH "/%s", names[i]);
        if (unlink(path) == 0) ESP_LOGI(TAG, "apagado %s (loop)", names[i]);
        free_b = sd_free();
    }
    free(names);
}

/* ── escritor ───────────────────────────────────────────────────────────── */
static void make_hdr(uint8_t *h, uint8_t type, uint32_t len, uint32_t ts, uint32_t crc)
{
    h[0] = 'C'; h[1] = 'D'; h[2] = 'K'; h[3] = 0xA5;
    h[4] = type; h[5] = 0;
    taskENTER_CRITICAL(&s_seq_mux);
    uint16_t seq = s_seq++;
    taskEXIT_CRITICAL(&s_seq_mux);
    memcpy(h + 6, &seq, 2);
    memcpy(h + 8, &len, 4);
    memcpy(h + 12, &ts, 4);
    memcpy(h + 16, &crc, 4);
}

static void wr_fail(const char *why)
{
    ESP_LOGE(TAG, "%s (errno %d)", why, errno);
    snprintf(s_err, sizeof s_err, "%s", why);
    s_wr_failed = true;
    if (s_fd >= 0) close(s_fd);
    s_fd = -1;
    s_stage_n = 0;
}

static bool stage_flush(void)
{
    size_t off = 0;
    while (off < s_stage_n) {
        int w = write(s_fd, s_stage + off, s_stage_n - off);
        if (w <= 0) return false;
        off += w;
    }
    s_written += s_stage_n;
    s_seg_bytes += s_stage_n;
    s_stage_n = 0;
    return true;
}

static bool stage_put(const uint8_t *p, size_t n)
{
    while (n) {
        size_t k = STAGE_SIZE - s_stage_n;
        if (k > n) k = n;
        memcpy(s_stage + s_stage_n, p, k);
        s_stage_n += k;
        p += k;
        n -= k;
        if (s_stage_n == STAGE_SIZE && !stage_flush()) return false;
    }
    return true;
}

static bool seg_open(uint32_t ts)
{
    char path[64];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* ficam N segmentos completos + o que se abre agora: pelo menos os últimos N minutos */
    uint64_t need = s_last_seg_bytes * 3;
    prune(s_act.minutes * 60000 / SEG_MS, need > MIN_FREE ? need : MIN_FREE);
    snprintf(path, sizeof path, DIR_PATH "/s%05u_%05u.cdk", (unsigned)s_session, (unsigned)s_seg);
    s_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    xSemaphoreGive(s_lock);
    if (s_fd < 0) {
        wr_fail("não foi possível criar o segmento no cartão");
        return false;
    }
    s_seg_t0 = ts;
    s_seg_bytes = 0;
    char meta[256];
    int n = snprintf(meta, sizeof meta,
        "{\"v\":1,\"session\":%u,\"seg\":%u,\"size\":\"%s\",\"w\":%d,\"h\":%d,\"fps\":%d,\"q\":%d,"
        "\"mic\":%s,\"rate\":%d,\"seg_ms\":%d,\"t0\":%u}",
        (unsigned)s_session, (unsigned)s_seg, s_act.size, s_w, s_h, s_act.fps, s_act.quality,
        s_act.mic ? "true" : "false", MIC_RATE, SEG_MS, (unsigned)ts);
    uint8_t h[LINK_HDR_LEN];
    make_hdr(h, PKT_JSON, n, ts, esp_rom_crc32_le(0, (uint8_t *)meta, n));
    if (!stage_put(h, sizeof h) || !stage_put((uint8_t *)meta, n)) {
        wr_fail("erro de escrita no cartão");
        return false;
    }
    return true;
}

static void seg_close(void)
{
    if (s_fd < 0) return;
    if (!stage_flush() || fsync(s_fd) != 0) {
        wr_fail("erro de escrita no cartão");
        return;
    }
    close(s_fd);
    s_fd = -1;
    s_last_seg_bytes = s_seg_bytes;
}

static void writer_task(void *arg)
{
    int64_t last_sync = 0;
    for (;;) {
        size_t sz;
        uint8_t *it = xRingbufferReceive(s_rb, &sz, pdMS_TO_TICKS(500));
        if (it) {
            uint8_t type = it[4];
            uint32_t ts;
            memcpy(&ts, it + 12, 4);
            if (type == T_END) {
                seg_close();
                if (s_session) ESP_LOGI(TAG, "sessão %u fechada: %u segmentos, %u quadros, %u perdidos",
                                        (unsigned)s_session, (unsigned)s_seg + 1, (unsigned)s_frames, (unsigned)s_drops);
                xSemaphoreGive(s_closed);
            } else if (!s_wr_failed) {
                if (s_fd < 0 && s_rec) {            /* 1.º item da sessão */
                    s_session = ++s_max_session;
                    s_seg = 0;
                    seg_open(ts);
                } else if (s_fd >= 0 && type == PKT_JPEG && (int32_t)(ts - s_seg_t0) >= SEG_MS) {
                    seg_close();                    /* minuto completo: segmento novo num quadro */
                    s_seg++;
                    if (!s_wr_failed) seg_open(ts);
                }
                if (s_fd >= 0 && !stage_put(it, sz)) wr_fail("erro de escrita no cartão (cheio ou retirado?)");
            }
            vRingbufferReturnItem(s_rb, it);
        }
        int64_t now = esp_timer_get_time() / 1000;
        if (s_fd >= 0 && now - last_sync >= SYNC_MS) {
            last_sync = now;
            if (!stage_flush() || fsync(s_fd) != 0) wr_fail("erro de escrita no cartão (cheio ou retirado?)");
        }
    }
}

/* ── produtores ─────────────────────────────────────────────────────────── */
static bool rb_push(uint8_t type, const void *data, size_t len, uint32_t ts)
{
    void *item;
    if (xRingbufferSendAcquire(s_rb, &item, LINK_HDR_LEN + len, 0) != pdTRUE) return false;
    make_hdr(item, type, len, ts, len ? esp_rom_crc32_le(0, data, len) : 0);
    if (len) memcpy((uint8_t *)item + LINK_HDR_LEN, data, len);
    return xRingbufferSendComplete(s_rb, item) == pdTRUE;
}

bool solo_audio_wanted(void) { return s_rec && s_act.mic; }

void solo_audio(const int16_t *pcm, size_t bytes, uint32_t t_ms)
{
    if (!s_rec || !rb_push(PKT_AUDIO, pcm, bytes, t_ms)) s_adrops++;
}

/* ── decisão e captura ──────────────────────────────────────────────────── */
static void rec_start(void)
{
    s_act = s_cfg;
    if (camx_solo_begin(s_act.size, s_act.quality, &s_w, &s_h) != 0) {
        snprintf(s_err, sizeof s_err, "tamanho %s inválido", s_act.size);
        s_wr_failed = true;
        return;
    }
    s_saved_gain = mic_gain();
    mic_set_gain(s_act.gain);
    s_frames = s_drops = s_adrops = 0;
    s_written = 0;
    s_rec_started_s = esp_timer_get_time() / 1000000;
    xSemaphoreTake(s_closed, 0);
    s_rec = true;
    ESP_LOGI(TAG, "a gravar no cartão: %s %d q/s, qualidade %d, som %s, últimos %d min",
             s_act.size, s_act.fps, s_act.quality, s_act.mic ? "sim" : "não", s_act.minutes);
}

static void rec_stop(void)
{
    s_rec = false;
    while (!rb_push(T_END, NULL, 0, 0)) vTaskDelay(pdMS_TO_TICKS(20));
    if (xSemaphoreTake(s_closed, pdMS_TO_TICKS(8000)) != pdTRUE) ESP_LOGW(TAG, "o escritor não fechou a tempo");
    camx_solo_end();
    mic_set_gain(s_saved_gain);
}

static void check_heat(void)
{
    float t;
    if (!s_temp_fn || !s_temp_fn(&t)) return;
    s_temp = t;
    if (t >= HOT_C) s_heat = 2;
    else if (t >= WARM_C) s_heat = s_heat == 2 ? 2 : 1;
    else if (t <= COOL_C) s_heat = 0;
    else if (s_heat == 2) s_heat = 1;
}

/* Sinal de arranque: o LED só acende aqui, depois fica apagado. Com o cartão já iniciado em
 * modo de 1 bit, o D3 é ignorado, por isso baixá-lo não incomoda as escritas. */
static void led_task(void *arg)
{
    int pattern = (int)(intptr_t)arg;
    if (pattern == 1) {
        gpio_set_level(PIN_LED, 0);
        vTaskDelay(pdMS_TO_TICKS(3000));
    } else {
        for (int i = 0; i < 3; i++) {
            gpio_set_level(PIN_LED, 0);
            vTaskDelay(pdMS_TO_TICKS(150));
            gpio_set_level(PIN_LED, 1);
            vTaskDelay(pdMS_TO_TICKS(250));
        }
    }
    gpio_set_level(PIN_LED, 1);
    vTaskDelete(NULL);
}

static void led_signal(int pattern)
{
    xTaskCreate(led_task, "solo-led", 2048, (void *)(intptr_t)pattern, 2, NULL);
}

void solo_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));            /* o detetor de SOF começa por assumir host */
    int64_t host_seen = esp_timer_get_time();
    int64_t next_frame = 0, last_heat = 0, last_mount = esp_timer_get_time();
    bool signalled = false;                     /* um só sinal por ligação à energia */
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (usb_serial_jtag_is_connected()) host_seen = now;
        bool no_host = now - host_seen >= NO_HOST_MS * 1000LL;
        bool forced = s_force_until > now;
        if (now - last_heat > 2000000) {
            last_heat = now;
            check_heat();
        }
        /* cartão posto depois do arranque, ou erro de escrita: volta a montar de vez em quando */
        if (s_cfg.on && no_host && !s_rec && (!s_mounted || s_wr_failed) && now - last_mount > MOUNT_RETRY_US) {
            last_mount = now;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_wr_failed) sd_unmount();
            sd_mount(false);
            xSemaphoreGive(s_lock);
        }
        bool want = s_mounted && !s_wr_failed && !s_busy && (forced || (s_cfg.on && no_host));
        if (!signalled && s_cfg.on && no_host && !forced) {
            signalled = true;
            led_signal(want ? 1 : 2);
        }
        if (want && !s_rec) rec_start();
        else if (!want && s_rec) rec_stop();
        if (!s_rec || s_heat == 2) {                /* parado, ou quente: só o som continua */
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        int fps = s_act.fps;
        if (s_heat == 1 && fps > 1) fps /= 2;
        int64_t period = 1000000 / fps;
        if (next_frame > now) {
            int64_t wait = next_frame - now;
            vTaskDelay(pdMS_TO_TICKS(wait > 100000 ? 100 : (wait / 1000 ? wait / 1000 : 1)));
            continue;
        }
        next_frame = next_frame + period < now ? now + period : next_frame + period;
        camera_fb_t *fb = camx_solo_grab();
        if (!fb) continue;
        uint32_t ts = fb->timestamp.tv_sec * 1000 + fb->timestamp.tv_usec / 1000;
        if (xRingbufferGetCurFreeSize(s_rb) < fb->len + LINK_HDR_LEN + AUDIO_RESERVE
            || !rb_push(PKT_JPEG, fb->buf, fb->len, ts))
            s_drops++;
        else
            s_frames++;
        camx_solo_return(fb);
    }
}

/* ── comandos do host ───────────────────────────────────────────────────── */
bool solo_recording(void) { return s_rec; }

void solo_host_active(void)
{
    if (s_force_until > esp_timer_get_time()) return;    /* teste pedido pelo próprio host */
    for (int i = 0; s_rec && i < 100; i++) vTaskDelay(pdMS_TO_TICKS(50));
}

static void busy(bool on)
{
    if (on) {
        s_busy++;
        for (int i = 0; s_rec && i < 100; i++) vTaskDelay(pdMS_TO_TICKS(50));
    } else {
        s_busy--;
    }
}

void solo_info_json(cJSON *o)
{
    cJSON *j = cJSON_AddObjectToObject(o, "solo");
    cJSON_AddBoolToObject(j, "on", s_cfg.on);
    cJSON_AddStringToObject(j, "size", s_cfg.size);
    cJSON_AddNumberToObject(j, "fps", s_cfg.fps);
    cJSON_AddNumberToObject(j, "quality", s_cfg.quality);
    cJSON_AddBoolToObject(j, "mic", s_cfg.mic);
    cJSON_AddNumberToObject(j, "gain", s_cfg.gain);
    cJSON_AddNumberToObject(j, "minutes", s_cfg.minutes);
    cJSON_AddNumberToObject(j, "seg_s", SEG_MS / 1000);
    cJSON_AddBoolToObject(j, "sd", s_mounted);
    cJSON_AddBoolToObject(j, "sd_spi", s_spi_mode);
    cJSON_AddBoolToObject(j, "recording", s_rec);
    int64_t left = (s_force_until - esp_timer_get_time()) / 1000000;
    cJSON_AddNumberToObject(j, "test_s", left > 0 ? (double)left : 0);
    if (s_err[0]) cJSON_AddStringToObject(j, "err", s_err);
    cJSON_AddNumberToObject(j, "frames", s_frames);
    cJSON_AddNumberToObject(j, "drops", s_drops);
    cJSON_AddNumberToObject(j, "audio_drops", s_adrops);
    cJSON_AddNumberToObject(j, "written", (double)s_written);
    cJSON_AddNumberToObject(j, "session", s_session);
    if (s_rec) cJSON_AddNumberToObject(j, "rec_s", (double)(esp_timer_get_time() / 1000000 - s_rec_started_s));
    if (s_heat) cJSON_AddStringToObject(j, "heat", s_heat == 2 ? "quente: só som" : "morno: metade dos quadros");
}

int solo_set(const cJSON *req)
{
    solo_cfg_t c = s_cfg;
    const cJSON *v;
    if ((v = cJSON_GetObjectItem(req, "on")) && cJSON_IsBool(v)) c.on = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(req, "mic")) && cJSON_IsBool(v)) c.mic = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(req, "size"))) {
        if (!cJSON_IsString(v) || !camx_valid_size(v->valuestring) || strlen(v->valuestring) >= sizeof c.size) return -3;
        strlcpy(c.size, v->valuestring, sizeof c.size);
    }
#define NUM(key, field, lo, hi) \
    if ((v = cJSON_GetObjectItem(req, key))) { \
        if (!cJSON_IsNumber(v) || v->valueint < (lo) || v->valueint > (hi)) return -3; \
        c.field = v->valueint; \
    }
    NUM("fps", fps, 1, 15)
    NUM("quality", quality, 6, 40)
    NUM("gain", gain, 1, 16)
    NUM("minutes", minutes, 1, 1440)
#undef NUM
    if ((v = cJSON_GetObjectItem(req, "test"))) {
        if (!cJSON_IsNumber(v) || v->valueint < 0 || v->valueint > 600) return -3;
        if (v->valueint && !s_mounted) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            sd_mount(false);
            xSemaphoreGive(s_lock);
            if (!s_mounted) return -6;
        }
        s_force_until = v->valueint ? esp_timer_get_time() + v->valueint * 1000000LL : 0;
    }
    if (memcmp(&c, &s_cfg, sizeof c)) {
        s_cfg = c;
        cfg_save();
    }
    return 0;
}

int solo_sd_json(cJSON *o)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_mounted && !s_rec) sd_mount(false);
    cJSON_AddBoolToObject(o, "mounted", s_mounted);
    if (s_err[0]) cJSON_AddStringToObject(o, "err", s_err);
    if (!s_mounted) {
        xSemaphoreGive(s_lock);
        return 0;
    }
    uint64_t total = 0, free_b = 0;
    esp_vfs_fat_info(MOUNT, &total, &free_b);
    cJSON_AddNumberToObject(o, "total", (double)total);
    cJSON_AddNumberToObject(o, "free", (double)free_b);
    cJSON_AddStringToObject(o, "card", s_card->cid.name);
    char (*names)[NAME_LEN];
    int n = list_segs(&names);
    cJSON *arr = cJSON_AddArrayToObject(o, "files");
    char path[64];
    for (int i = 0; i < n; i++) {
        struct stat st;
        snprintf(path, sizeof path, DIR_PATH "/%s", names[i]);
        if (stat(path, &st) != 0) continue;
        cJSON *e = cJSON_CreateArray();
        cJSON_AddItemToArray(e, cJSON_CreateString(names[i]));
        cJSON_AddItemToArray(e, cJSON_CreateNumber(st.st_size));
        cJSON_AddItemToArray(arr, e);
    }
    free(names);
    xSemaphoreGive(s_lock);
    return 0;
}

int solo_send_file(const char *name, uint32_t off, uint32_t len, uint32_t *size, uint32_t *sent)
{
    *size = *sent = 0;
    if (!name || !seg_name_ok(name, NULL, NULL)) return -3;
    if (!s_mounted) return -6;
    uint8_t *buf = heap_caps_malloc(4 + XFER_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) return -2;
    busy(true);
    char path[64];
    snprintf(path, sizeof path, DIR_PATH "/%s", name);
    int r = 0;
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        r = -7;
    } else {
        *size = st.st_size;
        if (off > *size) off = *size;
        if (!len || off + len > *size) len = *size - off;
        if (lseek(fd, off, SEEK_SET) != (off_t)off) r = -7;
        while (!r && *sent < len) {
            uint32_t k = len - *sent > XFER_CHUNK ? XFER_CHUNK : len - *sent;
            uint32_t pos = off + *sent;
            int got = read(fd, buf + 4, k);
            if (got <= 0) { r = -7; break; }
            memcpy(buf, &pos, 4);
            if (!link_send(PKT_FILE, buf, 4 + got)) { r = -4; break; }
            *sent += got;
        }
    }
    if (fd >= 0) close(fd);
    busy(false);
    free(buf);
    return r;
}

int solo_remove(const cJSON *req, int *count)
{
    *count = 0;
    if (!s_mounted) return -6;
    busy(true);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    char path[64];
    const cJSON *names = cJSON_GetObjectItem(req, "names");
    if (cJSON_IsTrue(cJSON_GetObjectItem(req, "all"))) {
        char (*list)[NAME_LEN];
        int n = list_segs(&list);
        for (int i = 0; i < n; i++) {
            snprintf(path, sizeof path, DIR_PATH "/%s", list[i]);
            if (unlink(path) == 0) (*count)++;
        }
        free(list);
    } else if (cJSON_IsArray(names)) {
        const cJSON *e;
        cJSON_ArrayForEach(e, names) {
            if (!cJSON_IsString(e) || !seg_name_ok(e->valuestring, NULL, NULL)) continue;
            snprintf(path, sizeof path, DIR_PATH "/%s", e->valuestring);
            if (unlink(path) == 0) (*count)++;
        }
    }
    xSemaphoreGive(s_lock);
    busy(false);
    return 0;
}

int solo_format(void)
{
    busy(true);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err;
    if (s_mounted) {
        err = esp_vfs_fat_sdcard_format(MOUNT, s_card);
    } else {
        err = sd_mount(true);
    }
    if (err == ESP_OK) {
        mkdir(DIR_PATH, 0755);
        s_max_session = 0;
        s_err[0] = 0;
        s_wr_failed = false;
    }
    xSemaphoreGive(s_lock);
    busy(false);
    return err == ESP_OK ? 0 : -7;
}

/* ── arranque ───────────────────────────────────────────────────────────── */
esp_err_t solo_init(bool (*temp_fn)(float *))
{
    s_temp_fn = temp_fn;
    s_lock = xSemaphoreCreateMutex();
    s_closed = xSemaphoreCreateBinary();
    cfg_load();
    s_stage = heap_caps_malloc(STAGE_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_rb = xRingbufferCreateWithCaps(RB_SIZE, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM);
    if (!s_stage || !s_rb) {
        snprintf(s_err, sizeof s_err, "sem memória para o modo solo");
        return ESP_ERR_NO_MEM;
    }
    gpio_config_t led = { .pin_bit_mask = 1ULL << PIN_LED, .mode = GPIO_MODE_OUTPUT };
    gpio_set_level(PIN_LED, 1);
    gpio_config(&led);
    gpio_set_level(PIN_LED, 1);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    sd_mount(false);
    xSemaphoreGive(s_lock);
    xTaskCreatePinnedToCore(writer_task, "solo-wr", 4096, NULL, 4, NULL, 0);
    return ESP_OK;
}
