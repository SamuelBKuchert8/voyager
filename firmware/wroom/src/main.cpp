// =====================================================================
//  ESP32-WROOM  <-  UART2 (921600 baud) vindo do ESP32-S3
//                ->  I2S (MAX98357A ou similar) -> alto-falante
//
//  S3 -> WROOM (texto terminado em '\n'):
//    "BEEP\n"                  bipe de confirmação
//    "ERR\n"                   bipe de erro
//    "AUDIO:<bytes>:<rate>\n"  seguido de <bytes> de PCM 16-bit mono little-endian
//    "STREAM:<rate>\n"         seguido de blocos [len 16-bit LE][PCM]; len=0 encerra
//                              (toca enquanto o áudio ainda chega do Gemini Live)
//    "MPAUSE\n" "MPLAY\n" "MNEXT\n" "MPREV\n"   controla a música do celular (Bluetooth/AVRCP)
//    "MHOLD\n" "MRESUME\n"   pausa a música só se estiver tocando / volta só se o MHOLD pausou
//    "VOL <voz> <música>\n"   volumes em % (0-200), escolhidos na tela Configurações do S3
//  WROOM -> S3 (1 byte):
//    'A'  a cada 1024 bytes consumidos (controle de fluxo)
//    'D'  concluído (áudio/bipe já tocou)
//    'E'  erro (timeout ou falha no I2S)
//  WROOM -> S3 (linha, só em repouso): "#<hex minúsculo>\n" com os dados da música
//    (hex minúsculo nunca contém 'A', 'D' ou 'E', então não confunde o controle de fluxo)
//
//  Bluetooth: o WROOM aparece no celular como caixa de som "Voyager" (A2DP).
//  A voz do assistente tem prioridade: enquanto ela toca, a música é descartada.
//
//  Fiação (cruzada, com GND comum):
//    S3 GPIO17 (TX) -> WROOM GPIO16 (RX2)
//    S3 GPIO18 (RX) <- WROOM GPIO17 (TX2)
// =====================================================================
#include <Arduino.h>
#include <driver/i2s.h>
#include <math.h>
#include "BluetoothA2DPSink.h"

// Amplificador I2S
#define I2S_BCK   26
#define I2S_LRC   25
#define I2S_DOUT  22
#define I2S_PORT  I2S_NUM_0

// Link UART com o S3
#define RX2_PIN   16
#define TX2_PIN   17
#define LINK_BAUD 921600
#define RX_BUFFER_BYTES 8192
#define CHUNK_BYTES     1024
#define RX_TIMEOUT_MS   3000
#define STREAM_TIMEOUT_MS 10000                   // pausa máxima entre blocos no streaming
#define MAX_AUDIO_BYTES (4UL * 1024UL * 1024UL)

#define DEFAULT_RATE   24000
#define BT_NAME        "Voyager"
// Log: 0 = só o essencial (erros, Bluetooth pronto/desconectou); 1 = tudo (metadados, áudio, comandos)
#define LOG_DET 0
#define DLOG(...) do { if (LOG_DET) Serial.printf(__VA_ARGS__); } while (0)
#define MUSIC_RATE     44100
#define MUSIC_PERCENT  160                        // volume máximo da música (o celular controla de 0 a isso; o limitador evita estourar)
#define VOLUME_PERCENT 145                        // 100 = original; acima disso o limitador suave evita estourar
// Valores em uso: começam nos padrões acima e o S3 manda os da tela Configurações ("VOL v m")
static volatile int g_voice_pct = VOLUME_PERCENT, g_music_pct = MUSIC_PERCENT;
#define GAIN_Q8        ((g_voice_pct * 256) / 100)
#define LIMIT_KNEE     24000                      // a partir daqui comprime em vez de cortar (som sem "rachado")

static inline int16_t apply_gain(int16_t s) {
  int32_t v = ((int32_t)s * GAIN_Q8) >> 8;
  int32_t a = v < 0 ? -v : v;
  if (a > LIMIT_KNEE) {                            // compressão suave: o excesso entra com 1/4 do valor
    a = LIMIT_KNEE + (a - LIMIT_KNEE) / 4;
    if (a > 32767) a = 32767;
    v = v < 0 ? -a : a;
  }
  return (int16_t)v;
}

// ------------------------------- I2S ---------------------------------
void setup_i2s() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  cfg.sample_rate = DEFAULT_RATE;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;    // estéreo: o mono é duplicado em L e R
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;
  cfg.fixed_mclk = 0;

  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  pins.bck_io_num = I2S_BCK;
  pins.ws_io_num = I2S_LRC;
  pins.data_out_num = I2S_DOUT;
  pins.data_in_num = I2S_PIN_NO_CHANGE;

  esp_err_t e1 = i2s_driver_install(I2S_PORT, &cfg, 0, NULL);
  esp_err_t e2 = i2s_set_pin(I2S_PORT, &pins);
  i2s_zero_dma_buffer(I2S_PORT);
  if (e1 != ESP_OK || e2 != ESP_OK) Serial.printf("[WROOM] ERRO I2S: install=%d pin=%d\n", (int)e1, (int)e2);
}

static bool i2s_write_all(const uint8_t* d, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t w = 0;
    esp_err_t e = i2s_write(I2S_PORT, d + off, len - off, &w, pdMS_TO_TICKS(1000));
    if (e != ESP_OK || w == 0) return false;
    off += w;
  }
  return true;
}

// Converte PCM16 mono (bytes little-endian) em estéreo com volume e envia ao I2S.
static bool play_pcm16_mono(const uint8_t* bytes, size_t nbytes) {
  static int16_t st[CHUNK_BYTES + 8];        // até 512 amostras mono -> 1024 int16 estéreo
  size_t samples = nbytes / 2;
  size_t i = 0;
  while (i < samples) {
    size_t n = samples - i;
    if (n > CHUNK_BYTES / 2) n = CHUNK_BYTES / 2;
    for (size_t k = 0; k < n; k++) {
      int16_t s = (int16_t)((uint16_t)bytes[(i + k) * 2] | ((uint16_t)bytes[(i + k) * 2 + 1] << 8));
      int16_t v = apply_gain(s);
      st[2 * k] = v;
      st[2 * k + 1] = v;
    }
    if (!i2s_write_all((const uint8_t*)st, n * 4)) return false;
    i += n;
  }
  return true;
}

static void play_int16_mono(const int16_t* mono, size_t n) {
  static int16_t st[512];                    // 256 amostras mono -> 512 int16 estéreo
  for (size_t k = 0; k < n; k++) {
    int16_t v = apply_gain(mono[k]);
    st[2 * k] = v;
    st[2 * k + 1] = v;
  }
  i2s_write_all((const uint8_t*)st, n * 4);
}

static void play_silence(uint32_t ms) {
  static int16_t zeros[256];                 // zerado por ser static
  uint32_t total = (uint32_t)DEFAULT_RATE * ms / 1000;
  while (total > 0) {
    uint32_t n = (total > 256) ? 256 : total;
    play_int16_mono(zeros, n);
    total -= n;
  }
}

static void play_tone(uint32_t freq, uint32_t ms) {
  i2s_set_sample_rates(I2S_PORT, DEFAULT_RATE);
  static int16_t mono[256];
  const uint32_t total = (uint32_t)DEFAULT_RATE * ms / 1000;
  const uint32_t fade = DEFAULT_RATE / 200;  // 5 ms de rampa (evita estalos)
  const float inc = 2.0f * (float)M_PI * (float)freq / (float)DEFAULT_RATE;
  float phase = 0;
  uint32_t done = 0;
  while (done < total) {
    uint32_t n = (total - done > 256) ? 256 : (total - done);
    for (uint32_t i = 0; i < n; i++) {
      uint32_t pos = done + i;
      float env = 1.0f;
      if (pos < fade) env = (float)pos / (float)fade;
      else if (total - pos < fade) env = (float)(total - pos) / (float)fade;
      mono[i] = (int16_t)(sinf(phase) * 9000.0f * env);
      phase += inc;
      if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
    }
    play_int16_mono(mono, n);
    done += n;
  }
}

// Nota de "sino": ataque de 4 ms e queda exponencial (som de notificação, sem estalo).
static void play_chime(float f, uint32_t ms, float dec, float amp) {
  i2s_set_sample_rates(I2S_PORT, DEFAULT_RATE);
  static int16_t mono[256];
  const uint32_t total = (uint32_t)DEFAULT_RATE * ms / 1000;
  const uint32_t att = DEFAULT_RATE * 4 / 1000;
  const float inc = 2.0f * (float)M_PI * f / (float)DEFAULT_RATE;
  float phase = 0;
  uint32_t done = 0;
  while (done < total) {
    uint32_t n = (total - done > 256) ? 256 : (total - done);
    for (uint32_t i = 0; i < n; i++) {
      uint32_t pos = done + i;
      float env = expf(-dec * (float)pos / (float)total);
      if (pos < att) env *= (float)pos / (float)att;
      if (total - pos < 120) env *= (float)(total - pos) / 120.0f;
      mono[i] = (int16_t)((sinf(phase) + 0.1f * sinf(2.0f * phase)) * amp * env);
      phase += inc;
      if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
    }
    play_int16_mono(mono, n);
    done += n;
  }
}

static void do_beep() {                      // chime de duas notas subindo (Mi6 -> Lá6)
  play_chime(1319, 110, 4.0f, 9500);              // mais alto: dá para ouvir de longe
  play_chime(1760, 200, 4.5f, 10000);
  play_silence(150);                         // garante que o som saiu do DMA
}

static void do_error_beep() {                // chime descendo, mais grave (Mi5 -> Si4)
  play_chime(659, 130, 4.0f, 7500);
  play_chime(494, 240, 4.5f, 7500);
  play_silence(200);
}

// ------------------------- RECEPÇÃO DO ÁUDIO -------------------------
static void drain_uart(uint32_t quiet_ms) {
  unsigned long t = millis();
  while (millis() - t < quiet_ms) {
    while (Serial2.available()) { Serial2.read(); t = millis(); }
    delay(1);
  }
}

static void receive_and_play(uint32_t total, uint32_t rate) {
  if (rate < 8000 || rate > 48000) rate = DEFAULT_RATE;
  i2s_set_sample_rates(I2S_PORT, rate);
  i2s_zero_dma_buffer(I2S_PORT);

  static uint8_t rx[CHUNK_BYTES + 4];
  uint32_t received = 0, chunk_acc = 0;
  uint8_t carry = 0;
  bool has_carry = false, ok = true;
  unsigned long last = millis();

  while (received < total) {
    int avail = Serial2.available();
    if (avail <= 0) {
      if (millis() - last > RX_TIMEOUT_MS) {
        Serial.printf("[WROOM] TIMEOUT! Parou em %u de %u bytes.\n", (unsigned)received, (unsigned)total);
        ok = false;
        break;
      }
      delay(1);
      continue;
    }

    size_t want = (size_t)avail;
    if (want > CHUNK_BYTES) want = CHUNK_BYTES;
    if (want > (size_t)(total - received)) want = (size_t)(total - received);

    size_t off = 0;
    if (has_carry) { rx[0] = carry; off = 1; has_carry = false; }
    size_t n = Serial2.readBytes(rx + off, want);
    if (n == 0) continue;
    received += n;
    last = millis();

    size_t have = off + n;
    if (have & 1) { carry = rx[have - 1]; has_carry = true; have--; }

    if (!play_pcm16_mono(rx, have)) {
      Serial.println("[WROOM] Falha no i2s_write.");
      ok = false;
      break;
    }

    chunk_acc += n;
    while (chunk_acc >= CHUNK_BYTES) { Serial2.write('A'); chunk_acc -= CHUNK_BYTES; }
  }

  if (ok) {
    play_silence(250);                       // espera o DMA esvaziar: o áudio já tocou
    Serial2.write('D');
    DLOG("[WROOM] Áudio reproduzido na íntegra.\n");
  } else {
    Serial2.write('E');
    drain_uart(300);
    i2s_zero_dma_buffer(I2S_PORT);
  }
}

// Lê exatamente n bytes da UART (false em timeout).
static bool read_n(uint8_t* d, size_t n, uint32_t to) {
  size_t got = 0;
  unsigned long last = millis();
  while (got < n) {
    int a = Serial2.available();
    if (a > 0) {
      size_t want = n - got;
      if ((size_t)a < want) want = (size_t)a;
      got += Serial2.readBytes(d + got, want);
      last = millis();
    } else {
      if (millis() - last > to) return false;
      delay(1);
    }
  }
  return true;
}

// Modo streaming: toca cada bloco assim que chega.
static void receive_stream(uint32_t rate) {
  if (rate < 8000 || rate > 48000) rate = DEFAULT_RATE;
  i2s_set_sample_rates(I2S_PORT, rate);
  i2s_zero_dma_buffer(I2S_PORT);

  static uint8_t rx[CHUNK_BYTES + 4];
  uint32_t total = 0, chunk_acc = 0;
  bool ok = true;

  for (;;) {
    uint8_t h[2];
    if (!read_n(h, 2, STREAM_TIMEOUT_MS)) { Serial.println("[WROOM] STREAM: timeout esperando bloco."); ok = false; break; }
    uint16_t n = (uint16_t)h[0] | ((uint16_t)h[1] << 8);
    if (n == 0) break;                                   // fim do áudio
    if (n > CHUNK_BYTES) { Serial.printf("[WROOM] STREAM: bloco inválido (%u)\n", n); ok = false; break; }
    if (!read_n(rx, n, STREAM_TIMEOUT_MS)) { Serial.println("[WROOM] STREAM: bloco incompleto."); ok = false; break; }
    if (!play_pcm16_mono(rx, n & ~1u)) { Serial.println("[WROOM] Falha no i2s_write."); ok = false; break; }
    total += n;
    chunk_acc += n;
    while (chunk_acc >= CHUNK_BYTES) { Serial2.write('A'); chunk_acc -= CHUNK_BYTES; }
  }

  if (ok) {
    play_silence(250);
    Serial2.write('D');
    DLOG("[WROOM] Streaming reproduzido: %u bytes.\n", (unsigned)total);
  } else {
    Serial2.write('E');
    drain_uart(300);
    i2s_zero_dma_buffer(I2S_PORT);
  }
}

// ----------------------------- BLUETOOTH -----------------------------
BluetoothA2DPSink a2dp_sink;
static SemaphoreHandle_t g_i2s_mtx;              // I2S é de quem pegar: música (Bluetooth) ou voz (S3)
static volatile bool g_voice = false;            // voz/bipe em andamento: a música é descartada
static volatile bool g_music_rate = false;       // I2S já está em 44,1 kHz para a música
static volatile int  g_bt_vol = 100;             // volume enviado pelo celular (0..127)
static volatile bool g_playing = false;
static volatile uint32_t g_music_samples = 0;    // amostras recebidas desta faixa (posição)
static char g_title[96] = "", g_artist[96] = "", g_album[96] = "";
static volatile uint32_t g_dur_ms = 0;
static volatile uint32_t g_meta_ver = 0;         // muda a cada metadado novo
static volatile unsigned long g_last_audio = 0;  // último pacote com som de verdade (não silêncio)
static volatile bool g_held = false;             // pausada pelo Voyager (para ouvir o comando): volta depois
static volatile unsigned long g_held_at = 0;
static volatile uint32_t g_duck_until = 0;      // MDUCK: música baixa por uns segundos (o S3 achou que pode ser "Voyager")
static volatile bool g_held_paused = false;      // o MHOLD pausou a música (então o MRESUME dá play)
#define HOLD_MAX_MS 90000                        // segurança: nunca fica presa em pausa mais que isso
#define PLAY_HOLD_MS 2500                        // sem som por esse tempo = pausada
static volatile bool g_status_known = false;     // o celular já mandou play/pause pelo AVRCP
static volatile unsigned long g_status_at = 0;   // quando chegou o último play/pause
static volatile uint32_t g_pos_ms = 0;           // posição informada pelo celular (AVRCP)
static volatile unsigned long g_pos_at = 0;
static volatile bool g_has_pos = false;
static volatile bool g_src_no_pos = false;       // este aparelho não manda a posição (ex.: PC/Windows): a tela não mexe a barra
static unsigned long g_play_since = 0;
static bool music_playing() {
  if (!a2dp_sink.is_connected()) return false;
  bool som = millis() - g_last_audio < PLAY_HOLD_MS;
  // celular disse que pausou: muda na hora. Mas se depois disso chegou som de verdade, o aviso ficou velho
  // (o PC/Windows avisa "parado" uma vez e não avisa mais quando toca): vale o som.
  if (g_status_known && !g_playing) return som && (long)(g_last_audio - g_status_at) > 1500;
  return som;
}
static uint32_t music_pos_ms() {
  uint32_t rate = a2dp_sink.sample_rate() ? a2dp_sink.sample_rate() : MUSIC_RATE;   // 44100 ou 48000 (PC)
  if (g_has_pos) {                               // posição exata do celular + o tempo desde o aviso
    uint32_t p = g_pos_ms + (music_playing() ? millis() - g_pos_at : 0);
    if (music_playing() && millis() - g_pos_at > 5000) {
      // a fonte parou de mandar a posição (PC/Windows não manda): segue contando o áudio a partir daqui
      g_music_samples = (uint32_t)((uint64_t)p * rate / 1000);
      g_has_pos = false;
      g_src_no_pos = true;
      DLOG("[BT] Posição: a fonte não manda mais; contando pelo áudio.\n");
    }
    return (g_dur_ms && p > g_dur_ms) ? g_dur_ms : p;
  }
  uint32_t p = (uint32_t)((uint64_t)g_music_samples * 1000 / rate);   // sem aviso: conta o áudio recebido
  return (g_dur_ms && p > g_dur_ms) ? g_dur_ms : p;
}

static void on_bt_audio(const uint8_t* data, uint32_t len) {
  {                                              // tocando = chegando som (pausado o celular para ou manda silêncio)
    const int16_t* smp = (const int16_t*)data;
    for (uint32_t i = 0; i < len / 2; i += 16)
      if (smp[i] > 64 || smp[i] < -64) { g_last_audio = millis(); break; }
  }
  // posição pelo áudio: só conta enquanto toca (o PC manda silêncio pausado e a barra andava sozinha)
  if (music_playing()) g_music_samples += len / 4;   // estéreo 16 bits = 4 bytes por amostra
  if (g_voice || g_held) return;                 // voz do Voyager tem prioridade / pausada para ouvir o comando
  if (xSemaphoreTake(g_i2s_mtx, 0) != pdTRUE) return;
  if (!g_music_rate) { i2s_set_sample_rates(I2S_PORT, MUSIC_RATE); g_music_rate = true; }
  static int16_t buf[1024];
  int v = g_bt_vol;
  // curva entre linear e quadrática: o volume do meio do celular já sai alto (antes 50% virava 25%)
  int32_t gain = (int32_t)g_music_pct * 256 / 100 * (4 * v * 127 + 6 * v * v) / (10 * 127 * 127);
  if ((int32_t)(g_duck_until - millis()) > 0) gain /= 10;  // abaixa ~20 dB: o microfone consegue ouvir o "Voyager"
  const int16_t* in = (const int16_t*)data;
  size_t n = len / 2;
  for (size_t i = 0; i < n && !g_voice; ) {
    size_t k = n - i; if (k > 1024) k = 1024;
    for (size_t j = 0; j < k; j++) {
      int32_t x = ((int32_t)in[i + j] * gain) >> 8;
      int32_t ax = x < 0 ? -x : x;
      if (ax > LIMIT_KNEE) {                       // limitador suave (mesmo da voz): alto sem "rachar"
        ax = LIMIT_KNEE + (ax - LIMIT_KNEE) / 4;
        if (ax > 32767) ax = 32767;
        x = x < 0 ? -ax : ax;
      }
      buf[j] = (int16_t)x;
    }
    size_t w = 0;
    i2s_write(I2S_PORT, buf, k * 2, &w, pdMS_TO_TICKS(100));
    i += k;
  }
  xSemaphoreGive(g_i2s_mtx);
}

static void copy_meta(char* dst, const uint8_t* src) {
  strncpy(dst, (const char*)src, 95);
  dst[95] = 0;
}

static void on_bt_meta(uint8_t id, const uint8_t* text) {
  DLOG("[BT] metadado %u: %s\n", (unsigned)id, (const char*)text);
  switch (id) {
    case ESP_AVRC_MD_ATTR_TITLE:
      if (strncmp(g_title, (const char*)text, 95) != 0) {   // faixa nova: posição volta a 0
        g_music_samples = 0; g_pos_ms = 0; g_pos_at = millis();
      }
      copy_meta(g_title, text); break;
    case ESP_AVRC_MD_ATTR_ARTIST: copy_meta(g_artist, text); break;
    case ESP_AVRC_MD_ATTR_ALBUM:  copy_meta(g_album, text); break;
    case ESP_AVRC_MD_ATTR_PLAYING_TIME: g_dur_ms = (uint32_t)atol((const char*)text); break;
    default: return;
  }
  g_meta_ver++;
}

static void on_bt_status(esp_avrc_playback_stat_t st) {
  g_playing = (st == ESP_AVRC_PLAYBACK_PLAYING);
  // (enquanto o Voyager está ouvindo/respondendo a música fica muda mesmo se você trocar de faixa ou der play
  //  no celular; ela volta com o MRESUME do S3 ou, por segurança, depois de HOLD_MAX_MS)
  g_status_known = true;
  g_status_at = millis();
  if (g_has_pos) { g_pos_ms = music_pos_ms(); g_pos_at = millis(); }
  DLOG("[BT] estado do player: %d\n", (int)st);
  g_meta_ver++;
}

static void on_bt_volume(int v) { g_bt_vol = v; }

static void on_bt_pos(uint32_t pos) {            // celular avisa a posição (ms) a cada 1 s e ao pular/arrastar
  g_pos_ms = pos; g_pos_at = millis(); g_has_pos = true; g_src_no_pos = false;
  g_meta_ver++;
}

static void setup_bt() {
  g_i2s_mtx = xSemaphoreCreateMutex();
  a2dp_sink.set_stream_reader(on_bt_audio, false);   // false: o I2S é nosso (a lib não mexe)
  a2dp_sink.set_avrc_metadata_attribute_mask(ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST |
                                             ESP_AVRC_MD_ATTR_ALBUM | ESP_AVRC_MD_ATTR_PLAYING_TIME);
  a2dp_sink.set_avrc_metadata_callback(on_bt_meta);
  a2dp_sink.set_avrc_rn_playstatus_callback(on_bt_status);
  a2dp_sink.set_on_volumechange(on_bt_volume);
  a2dp_sink.set_avrc_rn_play_pos_callback(on_bt_pos, 1);   // posição exata da música (a cada 1 s)
  a2dp_sink.start(BT_NAME);
  Serial.println("[WROOM] Bluetooth pronto: conecte o celular em \"" BT_NAME "\".");
}

// Voz (S3) pega o I2S: a música para de tocar na hora.
static bool g_voice_mtx = false;
static void voice_begin() {
  g_voice = true;
  g_voice_mtx = xSemaphoreTake(g_i2s_mtx, pdMS_TO_TICKS(500)) == pdTRUE;
  g_music_rate = false;
  i2s_zero_dma_buffer(I2S_PORT);
}
static void voice_end() {
  g_voice = false;
  if (g_voice_mtx) xSemaphoreGive(g_i2s_mtx);
  g_voice_mtx = false;
}

// Manda os dados da música para o S3 (tela). Só em repouso, nunca no meio de um comando.
static void send_hex(String& out, const char* s) {
  static const char hx[] = "0123456789abcdef";
  for (const uint8_t* p = (const uint8_t*)s; *p; p++) { out += hx[*p >> 4]; out += hx[*p & 15]; }
}
static void send_meta_if_needed() {
  static uint32_t sent_ver = 0xFFFFFFFF;
  static unsigned long last = 0;
  static bool sent_playing = false;
  bool conn = a2dp_sink.is_connected();
  static bool was_conn = false;
  if (was_conn && !conn) {                       // desconectou (vai trocar celular <-> PC): esquece a música anterior
    g_has_pos = false; g_pos_ms = 0; g_pos_at = millis(); g_music_samples = 0;
    g_dur_ms = 0; g_status_known = false; g_src_no_pos = false; g_play_since = 0;
    g_title[0] = g_artist[0] = g_album[0] = 0;
    g_meta_ver++;
    Serial.println("[BT] Desconectou: posição e duração zeradas.");
  }
  was_conn = conn;
  bool playing = music_playing();
  if (playing && !g_has_pos && !g_src_no_pos) {  // tocando 5 s sem nenhuma posição: o aparelho não manda
    if (!g_play_since) g_play_since = millis();
    else if (millis() - g_play_since > 5000) {
      g_src_no_pos = true;
      g_meta_ver++;
      DLOG("[BT] Este aparelho não manda a posição da música: a barra fica parada.\n");
    }
  } else if (!playing) g_play_since = 0;
  unsigned long every = playing ? 1000 : 5000;
  if (g_meta_ver == sent_ver && playing == sent_playing && millis() - last < every) return;
  if (playing != sent_playing) DLOG("[BT] %s\n", playing ? "tocando" : "pausada");
  sent_playing = playing;
  sent_ver = g_meta_ver;
  last = millis();
  char num[56];
  snprintf(num, sizeof(num), "\x1f%d\x1f%lu\x1f%lu\x1f%d\x1f%d", playing ? 1 : 0, (unsigned long)g_dur_ms,
           (unsigned long)music_pos_ms(), conn ? 1 : 0, g_src_no_pos ? 0 : 1);   // último: posição confiável
  String out = "#";
  out.reserve(700);
  send_hex(out, "M\x1f");
  send_hex(out, g_title);  send_hex(out, "\x1f");
  send_hex(out, g_artist); send_hex(out, "\x1f");
  send_hex(out, g_album);
  send_hex(out, num);
  out += '\n';
  Serial2.print(out);
}

// ----------------------------- SETUP/LOOP ----------------------------
void setup() {
  Serial.begin(115200);
  delay(500);

  Serial2.setRxBufferSize(RX_BUFFER_BYTES);   // deve vir antes do begin()
  Serial2.begin(LINK_BAUD, SERIAL_8N1, RX2_PIN, TX2_PIN);
  Serial2.setTimeout(50);

  setup_i2s();
  setup_bt();
  Serial.println("[WROOM] Pronto. Aguardando comandos do S3 na Serial2...");
}

void loop() {
  if (g_held && !g_voice && millis() - g_held_at > HOLD_MAX_MS) {   // o S3 não mandou MRESUME (reiniciou?)
    g_held = false;
    if (g_held_paused) a2dp_sink.play();
    g_held_paused = false;
    DLOG("[WROOM] Pausa do Voyager expirou: música de volta.\n");
  }
  if (!Serial2.available()) { send_meta_if_needed(); delay(1); return; }

  String linha = Serial2.readStringUntil('\n');
  linha.trim();
  if (linha.length() == 0) return;

  // Música: MHOLD pausa só se estiver tocando (e lembra); MRESUME volta só se foi o MHOLD que pausou.
  if (linha == "MHOLD") {
    bool tocando = music_playing();
    DLOG("[WROOM] MHOLD: conectado=%d tocando=%d\n", (int)a2dp_sink.is_connected(), (int)tocando);
    g_held = true;                               // nenhum som do Bluetooth até o MRESUME (mesmo se trocar de faixa)
    g_held_at = millis();
    g_held_paused = tocando;
    i2s_zero_dma_buffer(I2S_PORT);
    if (tocando) {
      a2dp_sink.pause();                         // pede ao celular para pausar (AVRCP)
      DLOG("[WROOM] Música: pausada para ouvir o comando\n");
    }
    Serial2.write('D'); return;
  }
  if (linha.startsWith("VOL ")) {                 // volumes da tela Configurações do S3
    int v = g_voice_pct, mu = g_music_pct;
    sscanf(linha.c_str(), "VOL %d %d", &v, &mu);
    g_voice_pct = v < 0 ? 0 : (v > 200 ? 200 : v);
    g_music_pct = mu < 0 ? 0 : (mu > 200 ? 200 : mu);
    DLOG("[WROOM] Volume: voz %d%%, música %d%%\n", (int)g_voice_pct, (int)g_music_pct);
    Serial2.write('D'); return;
  }
  if (linha == "MDUCK") { g_duck_until = millis() + 3000; Serial2.write('D'); return; }
  if (linha == "MRESUME") {
    bool voltar = g_held && g_held_paused;       // só dá play se fomos nós que pausamos
    g_held = false;
    g_held_paused = false;
    if (voltar) { a2dp_sink.play(); DLOG("[WROOM] Música: voltando\n"); }
    Serial2.write('D'); return;
  }
  if (linha == "MPAUSE")      { g_held = false; a2dp_sink.pause();    g_last_audio = 0; Serial2.write('D'); DLOG("[WROOM] Música: pausar\n"); return; }
  else if (linha == "MPLAY")  { g_held = false; a2dp_sink.play();     Serial2.write('D'); DLOG("[WROOM] Música: tocar\n"); return; }
  else if (linha == "MNEXT")  { g_held = false; a2dp_sink.next();     Serial2.write('D'); DLOG("[WROOM] Música: próxima\n"); return; }
  else if (linha == "MPREV")  { g_held = false; a2dp_sink.previous(); Serial2.write('D'); DLOG("[WROOM] Música: anterior\n"); return; }

  voice_begin();                                 // daqui para baixo o I2S é da voz/bipe
  if (linha == "BEEP") {
    DLOG("[WROOM] BEEP\n");
    do_beep();
    Serial2.write('D');
  } else if (linha == "ERR") {
    Serial.println("[WROOM] ERR");
    do_error_beep();
    Serial2.write('D');
  } else if (linha.startsWith("STREAM:")) {
    unsigned long rate = 0;
    sscanf(linha.c_str(), "STREAM:%lu", &rate);
    DLOG("[WROOM] STREAM @ %lu Hz\n", rate);
    receive_stream((uint32_t)rate);
  } else if (linha.startsWith("AUDIO:")) {
    unsigned long total = 0, rate = 0;
    if (sscanf(linha.c_str(), "AUDIO:%lu:%lu", &total, &rate) == 2 && total >= 2 && total <= MAX_AUDIO_BYTES) {
      total &= ~1UL;
      DLOG("[WROOM] AUDIO: %lu bytes @ %lu Hz\n", total, rate);
      receive_and_play((uint32_t)total, (uint32_t)rate);
    } else {
      Serial.printf("[WROOM] Header inválido: %.40s\n", linha.c_str());
      Serial2.write('E');
    }
  } else {
    Serial.printf("[WROOM] Linha desconhecida ignorada: %.40s\n", linha.c_str());
  }
  voice_end();
}
