// =====================================================================
//  ESP32-S3 N16R8 - Assistente de mesa
//
//  Fluxo:
//    Microfone I2S (INMP441) -> wake word "Voyager" no próprio S3 (microWakeWord, sem internet)
//      -> bipe + gravação do comando (VAD), enviada ao Gemini Live ENQUANTO a pessoa fala
//      -> Gemini Live (áudio nativo, voz Kore) responde em voz; hora, data e clima de Caxias
//         vão no prompt (NTP + Open-Meteo, dados do próprio S3)
//      -> fatos atuais: função pesquisar_internet -> sessão Live com Pesquisa Google
//      -> reserva: Groq Whisper (texto) + Gemini Live/TTS, se a conexão de voz falhar
//    -> UART 921600 baud -> ESP32-WROOM (I2S + MAX98357A + alto-falante + Bluetooth A2DP)
//
//  Protocolo S3 -> WROOM (texto terminado em '\n'):
//    "BEEP\n"                  bipe de confirmação (WROOM responde 'D' ao terminar)
//    "ERR\n"                   bipe de erro        (WROOM responde 'D' ao terminar)
//    "AUDIO:<bytes>:<rate>\n"  seguido de <bytes> de PCM 16-bit mono little-endian
//  WROOM -> S3 (1 byte):
//    'A'  1024 bytes consumidos (controle de fluxo)
//    'D'  concluído (áudio já tocou / bipe terminou)
//    'E'  erro (timeout ou falha no I2S)
// =====================================================================
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>
#include <soc/soc_memory_layout.h>   // esp_ptr_external_ram
#include <esp_system.h>
#include <ArduinoJson.h>

// Todos os JSON (clima, Gemini, Groq) ficam na PSRAM de 8 MB, não na RAM interna.
struct PsramAllocator : ArduinoJson::Allocator {
  void* allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
};
static PsramAllocator g_psram_alloc;
#include <math.h>
#include <time.h>
#include <Preferences.h>
#include <mbedtls/base64.h>
#include <esp_wifi.h>

// Credenciais ficam fora do código-fonte, em include/secrets.h
#include "secrets.h"
#if __has_include("agenda_secret.h")         // endereço da ponte Google Agenda/Gmail (com a chave): fica fora do código
#include "agenda_secret.h"
#endif
#include <initializer_list>
#include "lwip/dns.h"                            // DNS reserva (net_check) — fora do #if: compila mesmo sem a agenda
#include "wakeword.h"
#include "display.h"     // tela ILI9341 (estados do Voyager)   // wake word local (microWakeWord)
// Pilha da tarefa principal (loop): era 8 KB e sobravam só 2,2 KB numa ação da agenda. 12 KB dá folga.
SET_LOOP_TASK_STACK_SIZE(12 * 1024);
static bool g_local_wake = false;
static float g_wake_prob = 0;       // probabilidade da última detecção local
// Gravação -> Gemini em tempo real: a tarefa de envio manda a fala enquanto você ainda está falando
static volatile size_t g_rec_got = 0;            // amostras já gravadas em mic_buffer
static volatile bool g_rec_speaking = false;     // já começou a falar (mic_buffer não é mais deslocado)
static bool g_live_conn_ok = false;              // a voz direta chegou a conectar (senão a fala nem foi ouvida)
static String g_pre_cmd;                         // o que o Gemini ouviu quando a voz direta falhou
static int g_min_voice_ms = 250;                 // voz mínima no comando (sobe na chamada fraca)
static volatile bool g_rec_done = false;         // gravação terminou
static volatile unsigned long g_talk_at = 0;     // última conversa: a agenda não sincroniza logo depois (ele pode chamar de novo)

// ------------------------- IDENTIDADE --------------------------------
#define ASSISTANT_NAME "Voyager"          // VOYAGER-1 — Assistente Virtual de Mesa ("Sua voz vai mais longe")
#define WAKE_WORD      "voyager"          // palavra de ativação (minúsculas, como o Whisper transcreve)
// Variações que o Whisper escreve para "voyager" (a mais longa primeiro)
static const char* const WAKE_VARIANTS[] = {
  "voyagers", "voyageur", WAKE_WORD, "voiager", "voyajer", "voyage", "voiajer", "vóiajer", "boyager",
  "voya", "voia", "vóia", "boya", "voja"
};

// ------------------------- LOCAL (CLIMA/HORA) ------------------------
#define CITY_NAME     "Caxias do Sul"
#define CITY_LAT      "-29.168"
#define CITY_LON      "-51.179"
// Cidade em uso (padrão acima; trocada pela tela Configurações e salva na memória)
static String g_city = CITY_NAME, g_lat = CITY_LAT, g_lon = CITY_LON;
#define FW_VERSION "v_3205"
#define WIFI_FAST_MS     4000            // conexão direta ao ponto salvo
#define WIFI_ATTEMPT_MS  25000           // tempo máximo de uma tentativa de conexão
#define TZ_INFO       "<-03>3"            // UTC-3 (Brasília, sem horário de verão)
#define WEATHER_CACHE_MS (15UL * 60UL * 1000UL)

// ------------------------- CONFIGURAÇÃO ------------------------------
#define GROQ_URL     "https://api.groq.com/openai/v1/audio/transcriptions"
#define GROQ_MODEL   "whisper-large-v3-turbo"

// Gemini Live (voz). Tentados em ordem; o que funcionar fica como preferido.
// Os "2.5" têm a Pesquisa Google liberada na cota gratuita.
static const char* const LIVE_MODELS[] = {
  "gemini-2.5-flash-native-audio-preview-12-2025",
  "gemini-2.5-flash-native-audio-preview-09-2025"
  // 3.x removidos: outra voz. Só modelos 2.5 = mesma voz "Kore" em todas as respostas.
};
static const int N_LIVE_MODELS = sizeof(LIVE_MODELS) / sizeof(LIVE_MODELS[0]);
#define LIVE_HOST    "generativelanguage.googleapis.com"
#define LIVE_PATH    "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key="
#define LOCAL_LIVE_MODEL 0                 // índice em LIVE_MODELS usado primeiro em hora/data/clima (2 = gemini-3.8-live)
#define LIVE_VOICE   "Kore"                // Kore, Puck, Zephyr, Charon, Aoede...
#define LIVE_SETUP_TIMEOUT_MS  10000
#define LIVE_TOTAL_TIMEOUT_MS  45000       // inclui o tempo da Pesquisa Google
#define LIVE_FIRST_AUDIO_MS         6000   // sem busca: desiste do modelo se o 1º áudio não vier
#define LIVE_FIRST_AUDIO_SEARCH_MS 12000   // com busca
#define LIVE_THINK_EXTRA_MS        15000   // se o modelo está "pensando", espera mais esse tempo
#define USE_LIVE_AUDIO 1                   // 1 = manda a voz direto ao Gemini Live (sem Groq no comando); 0 = Groq + texto
#define LOG_DETALHADO 0                    // 1 = mostra tempos, clima, mensagens do Live (diagnóstico)
#define LIVE_END_IDLE_MS       4000        // sem dados por esse tempo após o áudio = fim da resposta

// Reserva: Gemini texto (cota maior) + Gemini TTS (10 por dia).
static const char* const TEXT_MODELS[] = {
  "gemini-3.5-flash-lite", "gemini-3.1-flash-lite", "gemini-2.5-flash-lite"
};
static const int N_TEXT_MODELS = sizeof(TEXT_MODELS) / sizeof(TEXT_MODELS[0]);
#define GEMINI_TTS_MODEL "gemini-3.1-flash-tts-preview"
#define GEMINI_TTS_VOICE "Kore"
#define TTS_MAX_CHARS    300

// Áudio de saída (Live e TTS devolvem PCM 16-bit mono 24 kHz)
#define OUT_RATE         24000
#define OUT_MAX_SECONDS  45
#define OUT_MAX_BYTES    ((size_t)OUT_RATE * 2 * OUT_MAX_SECONDS)   // ~2,1 MB na PSRAM
#define JSON_BUF_BYTES   (256 * 1024)                                // mensagens do Live (o TTS decodifica direto, sem buffer)

// Microfone I2S (INMP441 com L/R no GND => canal esquerdo)
#define I2S_SCK   11
#define I2S_WS    10
#define I2S_SD    12
#define I2S_PORT  I2S_NUM_0
#define SAMPLE_RATE 16000
#define MAX_RECORD_MS   14000       // limite do comando (era 10 s: frase longa com pausas cortava no limite)
#define AUDIO_BYTES_MAX ((size_t)SAMPLE_RATE * MAX_RECORD_MS / 1000 * 2)
#define STT_BODY_MAX    (AUDIO_BYTES_MAX + 2048)
#define MIC_SHIFT       13          // 32 bits -> 16 bits (menor = mais ganho; 13 = 2x, mais detalhe da voz de longe)
static int g_wshift = 12;                     // ganho atual da wake word (sobe o shift quando estoura)
#define WAKE_SHIFT           12     // ganho só para a wake word (14 = sem ganho, 13 = 2x, 12 = 4x)
#define USE_LOCAL_WAKE       1      // wake word no próprio S3 (microWakeWord)
#define LOCAL_WAKE_CUTOFF    0.50f  // chamada "normal" (perto)
#define WAKE_SOFT_CUTOFF     0.45f  // chamada fraca (longe/de costas): aceita sem música, mas exige fala de verdade depois do bipe
#define SOFT_MIN_VOICE_MS    500    // chamada fraca: precisa de 0,5 s de voz no comando (barulho de cadeira não passa)
#define WAKE_CUTOFF_MUSICA   0.45f  // com música: igual à chamada fraca (no teste, "Voyager" a 2-3 m com música deu 0,44-0,50)
#define LOCAL_WAKE_WINDOW    3      // média das últimas N inferências (30 ms cada)
#define WAKE_CONFIRM_MS      240    // depois de cruzar o corte, ouve mais este tempo e mede o pico (separa real de falso)
#define WAKE_CONFIRM_MIN     0.80f  // pico mínimo para aceitar (07/12: voz do jogo/chat passava com 0,60; o seu "Voyager" dá 0,9-1,0)
#define WAKE_CONFIRM_MUSICA  0.72f  // com música o pico real cai um pouco (deu 0,79 a 2-3 m)
#define NORM_TARGET     20000       // pico desejado do áudio enviado ao Whisper
#define NORM_MAX_GAIN   16.0f       // ganho digital máximo (voz de longe)

// Detecção de fim de fala do comando (blocos de 256 amostras = 16 ms).
#define VAD_RMS              450.0f   // mínimo de fala (na escala do MIC_SHIFT 13; equivale a ~225 no ganho antigo)
#define VAD_NOISE_FACTOR     1.7f   // fala precisa ser 2x o ruído de fundo (2,5x barrava voz de longe)
#define VAD_PEAK_FRACTION    0.30f   // fim da fala: abaixo de 30% do pico (com 20% o barulho de fundo segurava a gravação até 10 s)
#define VAD_WARMUP_BLOCKS    10
#define VAD_START_BLOCKS     5      // ~80 ms de voz seguida para começar (3 = 48 ms: um estalo já valia)
#define VAD_START_TIMEOUT_MS 4000   // após o bipe: tempo para começar a falar o comando (era 2,5 s)
#define CONVERSA_ESPERA_MS   8000   // após uma pergunta do Voyager: tempo para começar a responder (sem wake word)
#define CONVERSA_MAX_TURNOS  6      // quantas trocas anteriores o Gemini lembra dentro da conversa
// Fim da fala (o Gemini só começa a responder depois disso, então é o maior atraso que dá para cortar):
#define VAD_END_SILENCE_MS   650    // silêncio que encerra uma frase normal (era 1,4 s; Alexa usa ~0,7 s)
#define VAD_END_SILENCE_INI  1300   // logo no começo ("bah... deixa eu ver") espera um pouco mais (era 2 s)
#define VAD_INI_MS           1200   // "começo" = primeiros 1,2 s desde que começou a falar
#define VAD_PREROLL_MS       400
#define VAD_TAIL_MS          300
#define VAD_MIN_VOICE_MS     250    // menos que isso de voz no total = foi ruído: trata como "ninguém falou"

// Link UART com o WROOM
#define LINK_TX      17
#define LINK_RX      18
#define LINK_BAUD    921600
#define CHUNK_BYTES  1024
#define WINDOW       6              // 6 KB em voo (< buffer de 8 KB do WROOM)

// ---------------------------- GLOBAIS --------------------------------
static int16_t* mic_buffer  = nullptr;   // PCM do microfone
static uint8_t* stt_body    = nullptr;   // corpo multipart enviado ao Groq
static uint8_t* out_buffer  = nullptr;   // PCM de saída (Live ou TTS)
static uint8_t* json_buffer = nullptr;   // JSON do TTS / mensagens do Live
static int preferred_model = 0;
static int preferred_live  = 0;

// Destino em memória (PSRAM) para HTTPClient::writeToStream (trata chunked sozinho)
class PsramSink : public Stream {
 public:
  uint8_t* buf = nullptr;
  size_t cap = 0, len = 0;
  bool overflow = false;
  void begin(uint8_t* b, size_t c) { buf = b; cap = c; len = 0; overflow = false; }
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* d, size_t n) override {
    size_t room = cap - len;
    size_t m = (n < room) ? n : room;
    if (m) memcpy(buf + len, d, m);
    len += m;
    if (m < n) overflow = true;
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
};
static PsramSink sink;

// ------------------------------ WI-FI --------------------------------
// Redes conhecidas: as salvas pela tela de Wi-Fi (NVS "redes", até 5, a mais recente primeiro)
// + a do secrets.h. Ao conectar, usa a conhecida de sinal mais forte. g_ssid/g_pass = rede em uso.
#define WIFI_MAX_SAVED 5
static String g_ssid = WIFI_SSID, g_pass = WIFI_PASSWORD;
static String g_sv_ssid[WIFI_MAX_SAVED], g_sv_pass[WIFI_MAX_SAVED];
static int g_sv_n = 0;
static void wifi_saved_load() {
  Preferences pr;
  pr.begin("redes", true);
  g_sv_n = pr.getInt("n", 0);
  if (g_sv_n < 0 || g_sv_n > WIFI_MAX_SAVED) g_sv_n = 0;
  for (int i = 0; i < g_sv_n; i++) {
    g_sv_ssid[i] = pr.getString((String("s") + i).c_str(), "");
    g_sv_pass[i] = pr.getString((String("p") + i).c_str(), "");
  }
  pr.end();
  if (g_sv_n) { g_ssid = g_sv_ssid[0]; g_pass = g_sv_pass[0]; }   // começa pela última usada
  Serial.printf("[S3] Wi-Fi: %d rede(s) salva(s) pela tela.\n", g_sv_n);
}
static void wifi_saved_add(const String& ssid, const String& pass) {   // salva no topo (sem repetir)
  String s[WIFI_MAX_SAVED], p[WIFI_MAX_SAVED];
  int n = 0;
  s[n] = ssid; p[n] = pass; n++;
  for (int i = 0; i < g_sv_n && n < WIFI_MAX_SAVED; i++)
    if (g_sv_ssid[i] != ssid) { s[n] = g_sv_ssid[i]; p[n] = g_sv_pass[i]; n++; }
  Preferences pr;
  pr.begin("redes", false);
  for (int i = 0; i < n; i++) {
    g_sv_ssid[i] = s[i]; g_sv_pass[i] = p[i];
    pr.putString((String("s") + i).c_str(), s[i]);
    pr.putString((String("p") + i).c_str(), p[i]);
  }
  g_sv_n = n;
  pr.putInt("n", n);
  pr.end();
}
// Rede "sem internet": conectou, mas nem o DNS reserva resolve. Fica de lado por 10 min (usa outra rede salva).
static String g_bad_ssid = "";
static unsigned long g_bad_until = 0;
static volatile bool g_wifi_redo = false;
static bool wifi_known(const String& ssid, String* pass) {   // rede salva ou a do secrets.h?
  for (int i = 0; i < g_sv_n; i++) if (g_sv_ssid[i] == ssid) { if (pass) *pass = g_sv_pass[i]; return true; }
  if (ssid == WIFI_SSID) { if (pass) *pass = WIFI_PASSWORD; return true; }
  return false;
}

bool ensure_wifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  // Não cancela uma tentativa que ainda está em andamento (a conexão pode levar mais de 15 s).
  static unsigned long attempt_at = 0;
  bool in_progress = attempt_at != 0 && millis() - attempt_at < 60000;   // última busca há menos de 60 s
  if (!in_progress) {
    // Rede em malha (3 pontos): sempre busca e conecta no de sinal mais forte (sem atalho pelo ponto salvo).
    Serial.println("[S3] Conectando ao Wi-Fi...");
    WiFi.disconnect();
    delay(100);
    // A rede tem mais de um ponto de acesso (roteador + repetidor): escolhe o de sinal mais forte.
    // A busca às vezes não enxerga o ponto bom (e o ESP caía num ponto a -82 dBm): se o melhor achado
    // estiver fraco, busca de novo (até 3 vezes) e fica com o mais forte de todas as buscas.
    int best_rssi = -127, best_ch = 0, count = 0, n = 0;
    uint8_t best_bssid[6] = {0};
    String best_ssid = g_ssid, best_pass = g_pass;
    for (int scan = 0; scan < 3; scan++) {
      n = WiFi.scanNetworks(false, false);
      int c = 0;
      for (int i = 0; i < n; i++) {
        String pw;
        if (!wifi_known(WiFi.SSID(i), &pw)) continue;   // salva pela tela ou a do secrets.h
        c++;
        if (g_bad_ssid.length() && WiFi.SSID(i) == g_bad_ssid && (long)(g_bad_until - millis()) > 0) continue;   // sem internet há pouco
        if (WiFi.RSSI(i) > best_rssi) { best_rssi = WiFi.RSSI(i); best_ch = WiFi.channel(i); memcpy(best_bssid, WiFi.BSSID(i), 6);
                                        best_ssid = WiFi.SSID(i); best_pass = pw; }
      }
      if (c > count) count = c;
      if (best_rssi >= -67) break;                 // já achou um bom
      if (scan < 2) { WiFi.scanDelete(); Serial.printf("[S3] Wi-Fi: melhor ponto só %d dBm; procurando de novo...\n", best_rssi); }
    }
    if (best_rssi > -127) {
      Serial.printf("[S3] Wi-Fi: %d ponto(s) com esse nome; usando o mais forte (RSSI=%d dBm, canal %d)\n",
                    count, best_rssi, best_ch);
      WiFi.scanDelete();
      g_ssid = best_ssid; g_pass = best_pass;
      WiFi.begin(g_ssid.c_str(), g_pass.c_str(), best_ch, best_bssid);
    } else {
      Serial.printf("[S3] Wi-Fi: rede não apareceu na busca (%d redes vistas); tentando assim mesmo.\n", n);
      for (int i = 0; i < n; i++)                // mostra o nome exato de cada rede vista (entre aspas)
        Serial.printf("[S3]   rede vista: \"%s\" (%d dBm, canal %d)\n", WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i));
      WiFi.scanDelete();
      WiFi.begin(g_ssid.c_str(), g_pass.c_str());
    }
    attempt_at = millis();
  }
  unsigned long t0 = millis();
  uint32_t wait_ms = in_progress ? 3000 : WIFI_ATTEMPT_MS;   // tentativa já em andamento: só espera um pouco
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < wait_ms) delay(250);
  bool ok = WiFi.status() == WL_CONNECTED;
  if (ok) {
    attempt_at = 0;
    Serial.printf("[S3] Wi-Fi OK, IP %s, sinal %d dBm\n", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    Preferences pr;                              // guarda o ponto de acesso para o próximo boot
    pr.begin("wifi", false);
    pr.putBytes("bssid", WiFi.BSSID(), 6);
    pr.putInt("ch", WiFi.channel());
    pr.end();
  } else {
    Serial.println("[S3] Falha no Wi-Fi (a tentativa continua em segundo plano).");
  }
  return ok;
}

// Rede em malha: a cada 1 min (em repouso) busca os pontos de acesso sem desconectar;
// se outro ponto estiver bem mais forte que o atual, troca para ele. Se caiu, reconecta.
#define WIFI_ROAM_EVERY_MS 60000
#define WIFI_ROAM_MARGIN   8             // dB a mais que o atual para valer a troca
#define WIFI_ROAM_BELOW    -70           // abaixo disso procura um ponto melhor (só troca se for 10 dB melhor)
#include <esp_wifi.h>
static bool g_wifi_scanning = false;
void wifi_scan_abort() {                         // chamado ao ouvir "Voyager": a busca não pode atrasar a resposta
  if (!g_wifi_scanning) return;
  esp_wifi_scan_stop();
  WiFi.scanDelete();
  g_wifi_scanning = false;
}
static volatile int g_wifi_reason = 0;           // motivo da última queda (código do ESP-IDF)
static volatile unsigned long g_wifi_lost_at = 0;
static void wifi_event_log(arduino_event_id_t ev, arduino_event_info_t info) {
  if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    if (!g_wifi_lost_at) g_wifi_lost_at = millis();
    g_wifi_reason = info.wifi_sta_disconnected.reason;
  } else if (ev == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    if (g_wifi_lost_at) Serial.printf("[S3] Wi-Fi voltou em %lu ms (IP %s, %d dBm)\n", millis() - g_wifi_lost_at,
                                      WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    g_wifi_lost_at = 0;
  }
}
// Internet de verdade? (a rede pode conectar e não ter internet, ou o DNS do roteador falhar)
// 1ª falha: passa a usar DNS do Google/Cloudflare. Continua falhando ~3 min: desconecta e tenta outra rede salva.
static void net_check() {
  static unsigned long last = 0;
  static int falhas = 0;
  static bool dns_reserva = false;
  if (millis() - last < (falhas ? 20000UL : 60000UL)) return;
  last = millis();
  IPAddress ip;
  if (WiFi.hostByName("api.open-meteo.com", ip) == 1) {
    if (falhas) Serial.printf("[S3] Internet OK de novo (DNS %s).\n", dns_reserva ? "reserva" : "do roteador");
    falhas = 0;
    return;
  }
  falhas++;
  Serial.printf("[S3] Sem internet nesta rede (\"%s\"): DNS falhou (%d)\n", WiFi.SSID().c_str(), falhas);
  if (falhas == 1 || falhas % 6 == 0) {          // diagnóstico: endereço recebido e o que responde (por IP, sem DNS)
    auto tcp = [](IPAddress a, uint16_t p) { WiFiClient c; bool ok = c.connect(a, p, 1500); c.stop(); return ok ? "OK" : "não"; };
    IPAddress gw = WiFi.gatewayIP();
    Serial.printf("[S3] Rede: IP %s, máscara %s, gateway %s, DNS %s / %s, sinal %d dBm, BSSID %s, canal %d\n",
                  WiFi.localIP().toString().c_str(), WiFi.subnetMask().toString().c_str(), gw.toString().c_str(),
                  WiFi.dnsIP(0).toString().c_str(), WiFi.dnsIP(1).toString().c_str(), (int)WiFi.RSSI(),
                  WiFi.BSSIDstr().c_str(), (int)WiFi.channel());
    Serial.printf("[S3] Teste por IP: gateway:80 %s | gateway:53 %s | 1.1.1.1:443 %s | 8.8.8.8:53 %s\n",
                  tcp(gw, 80), tcp(gw, 53), tcp(IPAddress(1,1,1,1), 443), tcp(IPAddress(8,8,8,8), 53));
  }
  if (!dns_reserva) {
    ip_addr_t d1, d2;
    IP_ADDR4(&d1, 8, 8, 8, 8); IP_ADDR4(&d2, 1, 1, 1, 1);
    dns_setserver(0, &d1); dns_setserver(1, &d2);
    dns_reserva = true;
    Serial.println("[S3] Usando DNS reserva (8.8.8.8 e 1.1.1.1).");
    return;
  }
  if (falhas >= 9) {                             // ~3 min sem internet: esta rede fica de lado por 10 min
    g_bad_ssid = WiFi.SSID(); g_bad_until = millis() + 600000UL;
    Serial.printf("[S3] Rede \"%s\" sem internet: desconectando e procurando outra rede salva.\n", g_bad_ssid.c_str());
    falhas = 0; dns_reserva = false;
    g_wifi_redo = true;                          // o loop principal reconecta (pede endereço novo ao roteador)
  }
}
void wifi_maintain() {                           // nunca trava: busca e conexão em segundo plano
  static unsigned long last = 0, reconn_at = 0;
  static int tent = 0;
  static bool ev_ok = false;
  if (!ev_ok) { WiFi.onEvent(wifi_event_log); ev_ok = true; }
  bool& scanning = g_wifi_scanning;
  bool conn = WiFi.status() == WL_CONNECTED;
  if (conn) tent = 0;
  if (g_wifi_redo) { g_wifi_redo = false; WiFi.disconnect(false, true); delay(200); ensure_wifi(); return; }   // apaga a config antiga: DHCP do zero   // rede sem internet: busca outra salva
  if (!scanning) {
    if (!conn) {
      // caiu: primeiro deixa a reconexão automática agir (8 s). Antes a busca começava na hora e
      // interrompia essa reconexão, e ficava em loop de "caiu".
      if (g_wifi_lost_at && millis() - g_wifi_lost_at < 8000) return;
      if (millis() - reconn_at > 15000) {
        reconn_at = millis();
        tent++;
        Serial.printf("[S3] Wi-Fi caiu (motivo %d); tentativa %d...\n", (int)g_wifi_reason, tent);
        if (tent % 2 == 0) {                     // alterna: qualquer ponto da rede (o roteador escolhe)
          WiFi.disconnect(false, false);
          WiFi.begin(g_ssid.c_str(), g_pass.c_str());
        } else if (WiFi.scanNetworks(true, false) == WIFI_SCAN_FAILED) WiFi.reconnect();
        else scanning = true;
      }
      return;
    }
    if (millis() - last < (WiFi.RSSI() < -75 ? 15000UL : (unsigned long)WIFI_ROAM_EVERY_MS)) return;   // sinal ruim: procura mais vezes
    last = millis();
    if (WiFi.RSSI() >= WIFI_ROAM_BELOW) return;    // sinal bom: não precisa buscar
    WiFi.scanNetworks(true, false);              // busca em segundo plano (não trava a wake word)
    scanning = true;
    return;
  }
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) return;
  scanning = false;
  last = millis();
  if (n <= 0) { WiFi.scanDelete(); if (!conn) WiFi.reconnect(); return; }
  uint8_t cur[6] = {0};
  if (conn) memcpy(cur, WiFi.BSSID(), 6);
  int best = -1, cur_rssi = conn ? WiFi.RSSI() : -127;
  for (int i = 0; i < n; i++) {
    if (WiFi.SSID(i) != g_ssid) continue;
    if (conn && memcmp(WiFi.BSSID(i), cur, 6) == 0) cur_rssi = WiFi.RSSI(i);
    if (best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best)) best = i;
  }
  if (best >= 0 && (!conn || (memcmp(WiFi.BSSID(best), cur, 6) != 0 && WiFi.RSSI(best) >= cur_rssi + WIFI_ROAM_MARGIN))) {
    uint8_t bssid[6];
    memcpy(bssid, WiFi.BSSID(best), 6);
    int ch = WiFi.channel(best), rssi = WiFi.RSSI(best);
    WiFi.scanDelete();
    if (conn) Serial.printf("[S3] Wi-Fi: trocando para ponto mais forte (%d -> %d dBm, canal %d)\n", cur_rssi, rssi, ch);
    else Serial.printf("[S3] Wi-Fi: reconectando no mais forte (%d dBm, canal %d)\n", rssi, ch);
    WiFi.begin(g_ssid.c_str(), g_pass.c_str(), ch, bssid);   // conecta em segundo plano
    reconn_at = millis();
    return;
  }
  WiFi.scanDelete();
  if (!conn) WiFi.reconnect();
}

// ------------------------ CONFIGURAÇÕES (TELA) -----------------------
// Volumes (0-100) da voz e da música, tema e cidade do clima, salvos na memória (NVS "cfg").
bool wroom_command(const char* cmd);
bool update_weather(bool force);
static int g_vv = 72, g_mv = 80, g_tema = 0;     // 72 -> 144% e 80 -> 160% (os volumes de antes)
static void cfg_load() {
  Preferences pr;
  if (pr.begin("cfg", true)) {
    g_vv = pr.getInt("vv", g_vv); g_mv = pr.getInt("mv", g_mv); g_tema = pr.getInt("tema", 0);
    g_city = pr.getString("cid", g_city); g_lat = pr.getString("lat", g_lat); g_lon = pr.getString("lon", g_lon);
    pr.end();
  }
  Serial.printf("[S3] Config: voz %d%%, música %d%%, tema %d, cidade %s\n", g_vv, g_mv, g_tema, g_city.c_str());
}
static void cfg_save() {
  Preferences pr;
  pr.begin("cfg", false);
  pr.putInt("vv", g_vv); pr.putInt("mv", g_mv); pr.putInt("tema", g_tema);
  pr.putString("cid", g_city); pr.putString("lat", g_lat); pr.putString("lon", g_lon);
  pr.end();
}
static void cfg_send_volumes() {                 // WROOM: "VOL <voz%> <música%>" (0-200%)
  char b[24];
  snprintf(b, sizeof(b), "VOL %d %d", g_vv * 2, g_mv * 2);
  wroom_command(b);
}
static String url_enc(const String& s) {
  String o; char h[4];
  for (unsigned i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
    else if (c == ' ') o += "%20";
    else { snprintf(h, sizeof(h), "%%%02X", c); o += h; }
  }
  return o;
}
// Procura a cidade na Open-Meteo (geocodificação gratuita). true = achou e trocou.
static bool cfg_set_city(const String& nome) {
  if (WiFi.status() != WL_CONNECTED) return false;
  String url = "https://geocoding-api.open-meteo.com/v1/search?count=1&language=pt&format=json&name=" + url_enc(nome);
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http; http.setConnectTimeout(6000); http.setTimeout(8000);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  if (code != 200) { Serial.printf("[S3] Cidade: HTTP %d\n", code); http.end(); return false; }
  JsonDocument d(&g_psram_alloc);
  DeserializationError err = deserializeJson(d, http.getString());
  http.end();
  if (err || !d["results"][0]["name"].is<const char*>()) { Serial.printf("[S3] Cidade \"%s\" não encontrada.\n", nome.c_str()); return false; }
  JsonObject r = d["results"][0];
  g_city = (const char*)r["name"];
  g_lat = String((double)r["latitude"], 3);
  g_lon = String((double)r["longitude"], 3);
  Serial.printf("[S3] Cidade: %s (%s, %s) lat %s lon %s\n", g_city.c_str(), (const char*)(r["admin1"] | ""),
                (const char*)(r["country"] | ""), g_lat.c_str(), g_lon.c_str());
  cfg_save();
  display_set_city(g_city.c_str());
  update_weather(true);                          // clima da cidade nova
  return true;
}

// ------------------------ TELA DE WI-FI (TOQUE) ---------------------
// A tela pede a busca ('S') ou a conexão ('C'); aqui roda de verdade. Enquanto a tela está aberta a
// wake word fica pausada (o loop não escuta), então pode travar alguns segundos sem problema.
void wifi_ui_poll() {
  static bool was_open = false, was_muted = false;
  bool open = display_wifi_open();
  bool muted = display_mic_muted();
  if ((was_open && !open) || (was_muted && !muted)) wake_reset();   // fechou a tela / ligou o mic: escuta recomeça limpa
  if (muted != was_muted) Serial.printf("[S3] Microfone %s pela tela.\n", muted ? "DESLIGADO" : "ligado");
  was_open = open;
  was_muted = muted;
  if (open) {                                    // tela Sobre: IP, rede e sinal atualizados
    static unsigned long last_ab = 0;
    if (millis() - last_ab > 1000) {
      last_ab = millis();
      bool c = WiFi.status() == WL_CONNECTED;
      display_set_about(FW_VERSION, c ? WiFi.localIP().toString().c_str() : "", c ? WiFi.SSID().c_str() : "", c ? (int)WiFi.RSSI() : 0);
    }
  }
  char ssid[33], pass[64];
  char r = display_take_wifi_req(ssid, sizeof(ssid), pass, sizeof(pass));
  if (r == 'V' || r == 'T') {                    // volumes ou tema mudaram
    display_get_settings(&g_vv, &g_mv, &g_tema);
    cfg_save();
    if (r == 'V') cfg_send_volumes();
    Serial.printf("[S3] Config salva: voz %d%%, música %d%%, tema %d\n", g_vv, g_mv, g_tema);
    return;
  }
  if (r == 'R') { Serial.println("[S3] Reiniciando pela tela Configurações..."); delay(200); ESP.restart(); }
  if (r == 'G') {
    Serial.printf("[S3] Cidade: procurando \"%s\"...\n", ssid);
    bool ok = cfg_set_city(String(ssid));
    display_set_wifi_status(ok ? 1 : 2, ok ? g_city.c_str() : "Cidade não encontrada");
    return;
  }
  if (r == 'S') {
    wifi_scan_abort();
    Serial.println("[S3] Wi-Fi: buscando redes para a tela...");
    int n = WiFi.scanNetworks(false, false);
    static char ss[12][33]; int8_t rs[12]; bool lk[12], sv[12];
    int m = 0;
    for (int i = 0; i < n; i++) {
      String s = WiFi.SSID(i);
      if (s.length() == 0 || s.length() > 32) continue;   // rede oculta
      int j = 0;
      while (j < m && s != ss[j]) j++;          // malha: o mesmo nome aparece várias vezes, fica o mais forte
      if (j < m) { if (WiFi.RSSI(i) > rs[j]) rs[j] = WiFi.RSSI(i); continue; }
      if (m >= 12) continue;
      strncpy(ss[m], s.c_str(), 32); ss[m][32] = 0;
      rs[m] = WiFi.RSSI(i); lk[m] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN; sv[m] = wifi_known(s, nullptr);
      m++;
    }
    WiFi.scanDelete();
    for (int a = 0; a < m; a++)                  // mais forte primeiro
      for (int b = a + 1; b < m; b++)
        if (rs[b] > rs[a]) {
          char t[33]; memcpy(t, ss[a], 33); memcpy(ss[a], ss[b], 33); memcpy(ss[b], t, 33);
          int8_t tr = rs[a]; rs[a] = rs[b]; rs[b] = tr;
          bool tb = lk[a]; lk[a] = lk[b]; lk[b] = tb; tb = sv[a]; sv[a] = sv[b]; sv[b] = tb;
        }
    String cur = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("");
    display_set_wifi_list((const char (*)[33])ss, rs, lk, sv, m, cur.c_str());
    Serial.printf("[S3] Wi-Fi: %d rede(s) na tela.\n", m);
  } else if (r == 'C') {
    String s = ssid, p = pass;
    if (p.length() == 1 && p[0] == '\x01') { p = ""; wifi_known(s, &p); }   // rede salva: usa a senha guardada
    Serial.printf("[S3] Wi-Fi: conectando em \"%s\" pela tela...\n", s.c_str());
    wifi_scan_abort();
    String old_s = g_ssid, old_p = g_pass;
    g_wifi_lost_at = millis();                   // não deixa o wifi_maintain atrapalhar a tentativa
    WiFi.disconnect(false, false);
    delay(150);
    g_wifi_reason = 0;
    WiFi.begin(s.c_str(), p.c_str());
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
      delay(100);
      int rs = g_wifi_reason;                    // senha errada: o ESP avisa logo (não precisa esperar 15 s)
      if (millis() - t0 > 4000 && (rs == 15 || rs == 202 || rs == 204 || rs == 2)) break;
    }
    if (WiFi.status() == WL_CONNECTED) {
      g_ssid = s; g_pass = p;
      wifi_saved_add(s, p);
      Serial.printf("[S3] Wi-Fi: conectado em \"%s\" (%d dBm), rede salva.\n", s.c_str(), (int)WiFi.RSSI());
      display_set_wifi_status(1, "Conectado!");
    } else {
      int rs = g_wifi_reason;
      bool senha = rs == 15 || rs == 202 || rs == 204 || rs == 2;
      Serial.printf("[S3] Wi-Fi: não conectou em \"%s\" (motivo %d); voltando para \"%s\".\n", s.c_str(), rs, old_s.c_str());
      display_set_wifi_status(2, senha ? "Senha errada" : "Não conectou");
      WiFi.disconnect(false, false);
      delay(100);
      g_ssid = old_s; g_pass = old_p;
      WiFi.begin(g_ssid.c_str(), g_pass.c_str());   // volta para a rede de antes
    }
    g_wifi_lost_at = 0;
  }
}

// --------------------------- LINK UART -------------------------------
void link_drain() { while (Serial1.available()) Serial1.read(); }

// Espera 'D' ou 'E'. Retorna o caractere, ou 0 em timeout. Ignora os 'A'.
char link_wait_done(uint32_t timeout_ms) {
  unsigned long t0 = millis();
  while (millis() - t0 < timeout_ms) {
    while (Serial1.available()) {
      char c = (char)Serial1.read();
      if (c == 'D' || c == 'E') return c;
    }
    delay(2);
  }
  return 0;
}

// Manda um comando sem esperar a confirmação (para o meio da escuta: o microfone não pode parar).
// A confirmação 'D' que chega depois é ignorada pela leitura dos metadados e limpa no próximo comando.
void wroom_send_nowait(const char* cmd) {
  Serial1.print(cmd);
  Serial1.print('\n');
}

bool wroom_command(const char* cmd) {
  link_drain();
  Serial1.print(cmd);
  Serial1.print('\n');
  char r = link_wait_done(2500);
  if (r != 'D') Serial.printf("[S3] WROOM não confirmou '%s' (resp=%d)\n", cmd, (int)r);
  return r == 'D';
}

// --------------------------- MÚSICA (BLUETOOTH NO WROOM) -------------
// O celular toca música pelo Bluetooth do WROOM. Em repouso o WROOM manda "#<hex>\n" com
// nome, artista, álbum, estado e posição; o S3 mostra na tela e usa no contexto da IA.
struct MusicState { String title, artist, album; bool playing = false, conn = false; uint32_t dur = 0, pos = 0; };
static MusicState g_mu;
static unsigned long g_mu_play_at = 0;           // quando a música começou/parou (o começo da música às vezes imita "Voyager")
static String g_mu_action;                       // pedido da IA (pausar/tocar/proxima/anterior), feito ao terminar a fala
static bool g_mu_resume = false;                 // a música foi pausada para o Voyager falar: volta depois

// Botões da tela Música (toque): manda o comando ao WROOM sem esperar a resposta (a escuta não para).
static void touch_music_poll() {
  char c = display_take_touch_cmd();
  if (!c || !g_mu.conn) return;
  const char* cmd = c == 'P' ? "MPREV" : c == 'N' ? "MNEXT" : (g_mu.playing ? "MPAUSE" : "MPLAY");
  wroom_send_nowait(cmd);
  Serial.printf("[TOQUE] -> WROOM %s\n", cmd);
}
static portMUX_TYPE g_cov_mux = portMUX_INITIALIZER_UNLOCKED;
static char g_cov_artist[96] = "", g_cov_title[96] = "", g_cov_album[96] = "";
static volatile uint32_t g_cov_ver = 0;
static volatile uint32_t g_dur_fb = 0;           // duração achada na internet (o celular às vezes não manda: "--:--")
static volatile unsigned long g_cov_changed_at = 0;   // última mudança de nome/artista/álbum (espera assentar)          // muda quando a faixa muda (a tarefa de fundo busca a capa)

static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1); }

static void music_parse(const char* hex) {
  static char raw[700];
  int n = 0;
  for (const char* p = hex; p[0] && p[1] && n < (int)sizeof(raw) - 1; p += 2) {
    int a = hexv(p[0]), b = hexv(p[1]);
    if (a < 0 || b < 0) return;
    raw[n++] = (char)(a * 16 + b);
  }
  raw[n] = 0;
  const char* f[9] = {0};
  int k = 0;
  f[k++] = raw;
  for (int i = 0; i < n && k < 9; i++) if (raw[i] == 0x1f) { raw[i] = 0; f[k++] = raw + i + 1; }
  if (k < 8 || strcmp(f[0], "M") != 0) return;
  bool nova_faixa = g_mu.title != f[1] || g_mu.artist != f[2];
  bool nova = nova_faixa || g_mu.album != f[3];   // o álbum chega separado (às vezes depois do nome)
  bool was = g_mu.playing;
  g_mu.title = f[1]; g_mu.artist = f[2]; g_mu.album = f[3];
  g_mu.playing = f[4][0] == '1';
  if (nova_faixa) g_dur_fb = 0;
  g_mu.dur = (uint32_t)atol(f[5]); g_mu.pos = (uint32_t)atol(f[6]);
  if (!g_mu.dur) g_mu.dur = g_dur_fb;            // sem duração do Bluetooth: usa a do iTunes/Deezer
  g_mu.conn = f[7][0] == '1';
  bool pos_ok = k < 9 || f[8][0] != '0';         // o aparelho manda a posição? (PC/Windows não: a barra fica parada)
  display_set_music(f[1], f[2], f[3], g_mu.playing, g_mu.dur, pos_ok ? g_mu.pos : 0xFFFFFFFFu, g_mu.conn);
  if (was != g_mu.playing) { if (LOG_DETALHADO) Serial.printf("[MÚSICA] %s\n", g_mu.playing ? "tocando" : "pausada"); g_mu_play_at = millis(); }
  if (nova && g_mu.title.length()) {
    if (nova_faixa) Serial.printf("[MÚSICA] %s — %s\n", f[1], f[2]);
    g_cov_changed_at = millis();
    portENTER_CRITICAL(&g_cov_mux);
    strncpy(g_cov_artist, f[2], 95); g_cov_artist[95] = 0;
    strncpy(g_cov_title, f[1], 95);  g_cov_title[95] = 0;
    strncpy(g_cov_album, f[3], 95);  g_cov_album[95] = 0;
    g_cov_ver++;
    portEXIT_CRITICAL(&g_cov_mux);
  }
}

// Lê as linhas "#..." do WROOM (só em repouso; no meio de um comando elas não são enviadas).
void wroom_poll_meta() {
  static char line[1300];
  static int n = -1;                             // -1 = esperando '#'
  while (Serial1.available()) {
    char c = (char)Serial1.read();
    if (c == '#') { n = 0; continue; }
    if (n < 0) continue;
    if (c == 'A' || c == 'D' || c == 'E') continue;   // confirmações do WROOM (os metadados vêm em hex minúsculo)
    if (c == '\n') { line[n] = 0; music_parse(line); n = -1; continue; }
    if (n < (int)sizeof(line) - 1) line[n++] = c; else n = -1;
  }
}

// Ferramenta da IA: só anota o pedido; ele é feito quando o Voyager terminar de falar.
static String music_tool(const String& acao) {
  if (!g_mu.conn) return "Nenhum celular está conectado ao Bluetooth do Voyager.";
  if (acao != "pausar" && acao != "tocar" && acao != "proxima" && acao != "anterior") return "Ação desconhecida.";
  g_mu_action = acao;
  return "Feito.";
}

// Chamado ao voltar ao repouso: aplica o pedido da IA ou devolve a música que foi pausada.
static bool g_show_wx_after_fwd();
static void music_after_turn() {
  g_talk_at = millis();
  // Clima: só fala a resposta. A frase "Vou lhe mostrar na tela" e a tela Clima automática saíram;
  // a tela Clima vai abrir pelo toque (tela touch, no futuro).
  g_show_wx_after_fwd();
  String a = g_mu_action;
  g_mu_action = "";
  if (a.length()) {
    g_mu_resume = false;
    if (a == "pausar") wroom_command("MPAUSE");
    else if (a == "tocar") wroom_command("MPLAY");
    else if (a == "proxima") { wroom_command("MNEXT"); delay(150); wroom_command("MPLAY"); }
    else if (a == "anterior") { wroom_command("MPREV"); delay(150); wroom_command("MPLAY"); }
    return;
  }
  if (g_mu_resume) { g_mu_resume = false; wroom_command("MRESUME"); }   // só volta se o MHOLD pausou
}

static String music_context() {
  if (!g_mu.conn) return "";
  String s = "Um celular está conectado ao Bluetooth do Voyager e você pode controlar a música dele com a função controlar_musica "
             "(pausar, tocar, proxima, anterior); depois de usar, confirme em poucas palavras. ";
  if (g_mu.title.length())
    s += "Música atual: \"" + g_mu.title + "\"" + (g_mu.artist.length() ? " de " + g_mu.artist : String("")) +
         (g_mu.album.length() ? " (álbum " + g_mu.album + ")" : String("")) +
         (g_mu_resume ? ", pausada enquanto vocês conversam" : (g_mu.playing ? ", tocando" : ", pausada")) + ". ";
  return s;
}

// Capa do álbum: busca grátis na iTunes Search API (sem chave) e baixa o JPEG 200x200.
static String url_encode(const String& s) {
  String o;
  const char* hx = "0123456789ABCDEF";
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
    else if (c == ' ') o += '+';
    else { o += '%'; o += hx[c >> 4]; o += hx[c & 15]; }
  }
  return o;
}

static String clean_title(String t) {           // "Song (Remastered 2011) - feat. X" -> "Song"
  const char* cuts[] = {" (", " [", " - ", " feat", " Feat", " ft.", " Ft."};
  for (const char* c : cuts) { int i = t.indexOf(c); if (i > 0) t = t.substring(0, i); }
  t.trim();
  return t;
}

// Capas: tenta primeiro por HTTP simples (sem a negociação HTTPS, bem mais rápido no ESP);
// se o site exigir HTTPS, faz por HTTPS.
static volatile int g_http_answers = 0;          // respostas HTTP recebidas (0 = internet fora)
static bool http_plain_text(String url, String& body) {
  if (!url.startsWith("https://")) return false;
  url = "http://" + url.substring(8);
  WiFiClient c;
  HTTPClient h; h.setConnectTimeout(4000); h.setTimeout(5000);
  h.setUserAgent("VoyagerTCC/1.0 (ESP32-S3 desk assistant)");
  if (!h.begin(c, url)) return false;
  int code = h.GET();
  if (code > 0) g_http_answers++;
  if (code == 200) body = h.getString();
  h.end();
  return code == 200;
}
static bool http_get_text(const String& url, String& body) {
  if (http_plain_text(url, body)) return true;
  WiFiClientSecure c; c.setInsecure();   // o HTTPClient põe o timeout depois de conectar
  HTTPClient h; h.setConnectTimeout(6000); h.setTimeout(8000);
  h.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  h.setUserAgent("VoyagerTCC/1.0 (ESP32-S3 desk assistant)");
  if (!h.begin(c, url)) return false;
  int code = h.GET();
  if (code > 0) g_http_answers++;
  if (code == 200) body = h.getString();
  else Serial.printf("[MÚSICA] Capa: HTTP %d\n", code);
  h.end();
  return code == 200;
}

#define COVER_MAX (160 * 1024)
static uint8_t* g_cov_buf = nullptr;
static size_t http_get_bin_on(WiFiClient& c, const String& url, bool quiet);
static size_t http_get_bin(const String& url) {
  if (!g_cov_buf) g_cov_buf = (uint8_t*)ps_malloc(COVER_MAX);
  if (!g_cov_buf) return 0;
  String plain = url.startsWith("https://") ? String("http://") + url.substring(8) : String(url);
  String secure = url.startsWith("http://") ? String("https://") + url.substring(7) : String(url);   // o Deezer manda endereço http://
  {                                              // primeiro sem HTTPS (mais rápido)
    WiFiClient pc;
    size_t n = http_get_bin_on(pc, plain, true);
    if (n > 4 && ((g_cov_buf[0] == 0xFF && g_cov_buf[1] == 0xD8) || (g_cov_buf[0] == 0x89 && g_cov_buf[1] == 'P'))) return n;
  }
  for (int tent = 0; tent < 2; tent++) {          // HTTPS com 1 nova tentativa (erro de TLS às vezes é só do momento)
    if (tent) delay(300);
    WiFiClientSecure c; c.setInsecure();   // o HTTPClient põe o timeout depois de conectar
    size_t n = http_get_bin_on(c, secure, tent == 0);   // HTTPS só com endereço https:// (antes ia http:// e dava "invalid SSL record")
    if (n) return n;
  }
  Serial.printf("[MÚSICA] Capa: falhou o download de %s\n", secure.c_str());
  return 0;
}
static size_t http_get_bin_on(WiFiClient& c, const String& url, bool quiet) {
  HTTPClient h; h.setConnectTimeout(5000); h.setTimeout(8000);
  h.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);   // Cover Art Archive redireciona para o archive.org
  h.setUserAgent("VoyagerTCC/1.0 (ESP32-S3 desk assistant)");
  if (!h.begin(c, url)) return 0;
  int code = h.GET();
  if (code != 200) { if (!quiet) Serial.printf("[MÚSICA] Capa: download HTTP %d\n", code); h.end(); return 0; }
  int total = h.getSize();
  WiFiClient* st = h.getStreamPtr();
  size_t n = 0;
  unsigned long last = millis();
  while (n < COVER_MAX && (total < 0 || (int)n < total) && millis() - last < 5000) {
    int a = st->available();
    if (a > 0) { n += st->readBytes(g_cov_buf + n, min((size_t)a, COVER_MAX - n)); last = millis(); delay(1); }   // delay: deixa o núcleo 0 respirar (watchdog)
    else if (!st->connected()) break;
    else delay(5);
  }
  h.end();
  if (total > 0 && (int)n != total) return 0;
  return n;
}

// JPEG progressivo (marcador SOF2) a tela não decodifica: aí pede a versão PNG.
static bool jpeg_progressive(const uint8_t* d, size_t n) {   // anda segmento por segmento até achar o SOF
  if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
  for (size_t i = 2; i + 3 < n; ) {
    if (d[i] != 0xFF) { i++; continue; }
    uint8_t m = d[i + 1];
    if (m == 0xC2 || m == 0xC6 || m == 0xCA || m == 0xCE) return true;    // progressivo
    if (m == 0xC0 || m == 0xC1 || m == 0xDA) return false;
    if (m == 0xFF) { i++; continue; }
    if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
    i += 2 + ((d[i + 2] << 8) | d[i + 3]);
  }
  return false;
}

static String json_url_after(const String& body, const char* key) {   // valor de "key":"..." (tira os \/)
  int i = body.indexOf(key);
  if (i < 0) return "";
  i += strlen(key);
  String u = body.substring(i, body.indexOf('"', i));
  u.replace("\\/", "/");
  return u;
}

// Cache de capas na PSRAM: música repetida (ou voltar faixa) mostra a capa na hora, sem internet.
#define COVER_CACHE_N 64
struct CoverEntry { uint32_t key; uint8_t* data; size_t len; };
static CoverEntry g_cov_cache[COVER_CACHE_N] = {};
static int g_cov_next = 0;
static uint32_t cover_key(const char* a, const char* t) {   // FNV-1a de "artista|música"
  uint32_t h = 2166136261u;
  for (const char* p = a; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
  h = (h ^ '|') * 16777619u;
  for (const char* p = t; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
  return h ? h : 1;
}
static bool cover_from_cache(uint32_t key) {
  for (auto& e : g_cov_cache)
    if (e.key == key) { display_set_cover(e.data, e.len); return true; }
  return false;
}
static void cover_to_cache(uint32_t key, const uint8_t* d, size_t n) {
  CoverEntry& e = g_cov_cache[g_cov_next];
  g_cov_next = (g_cov_next + 1) % COVER_CACHE_N;
  if (e.data) free(e.data);
  e.data = (uint8_t*)ps_malloc(n);
  if (!e.data) { e.key = 0; e.len = 0; return; }
  memcpy(e.data, d, n);
  e.key = key; e.len = n;
}

// Compara nomes sem maiúsculas, acentos simples e pontuação ("AC/DC" == "acdc", "Beyoncé" ~ "beyonce").
static String norm_name(const String& in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = (uint8_t)in[i];
    if (c == 0xC3 && i + 1 < in.length()) {          // letras acentuadas comuns (UTF-8 latino)
      uint8_t d = (uint8_t)in[++i] | 0x20;
      if (d >= 0xA0 && d <= 0xA5) o += 'a'; else if (d == 0xA7) o += 'c';
      else if (d >= 0xA8 && d <= 0xAB) o += 'e'; else if (d >= 0xAC && d <= 0xAF) o += 'i';
      else if (d == 0xB1) o += 'n'; else if (d >= 0xB2 && d <= 0xB6) o += 'o'; else if (d >= 0xB9 && d <= 0xBC) o += 'u';
      continue;
    }
    if (isalnum(c)) o += (char)tolower(c);
  }
  return o;
}
static String first_artist(String a) {               // "A, B & C feat. D" -> "A"
  const char* seps[] = {",", " & ", " feat", " ft.", " x ", " e ", ";"};
  for (const char* sp : seps) { int i = a.indexOf(sp); if (i > 0) a = a.substring(0, i); }
  a.trim();
  return a;
}
static bool name_match(const String& a, const String& b) {   // um contém o outro (ex.: "Queen" e "Queen & Bowie")
  String x = norm_name(a), y = norm_name(b);
  if (x.length() < 2 || y.length() < 2) return false;
  return x.indexOf(y) >= 0 || y.indexOf(x) >= 0;
}

// Álbum de coletânea/trilha (artista "Various Artists" etc.). Antes eu aceitava QUALQUER artista com o
// mesmo nome de álbum, e "I Love You." do The Neighbourhood virou o "I Love You" da Diana Ross.
static bool is_compilation_artist(const String& an) {
  String a = norm_name(an);
  return a == "variousartists" || a == "variosartistas" || a == "variousartist" || a == "variosinterpretes" ||
         a.indexOf("soundtrack") >= 0 || a.indexOf("trilhasonora") >= 0 || a == "rockstargames" || a == "va";
}

// iTunes: pega até 15 resultados e escolhe o que bate o ARTISTA (e o álbum/música, quando dá).
static String itunes_pick(const String& term, const char* entity, const String& artist, const String& album, const String& title) {
  String body;
  if (!http_get_text(String("https://itunes.apple.com/search?media=music&limit=15&entity=") + entity +
                     "&term=" + url_encode(term), body)) return "";
  JsonDocument d(&g_psram_alloc);
  if (deserializeJson(d, body)) return "";
  String best;
  int best_score = 0;
  int total_res = d["results"].as<JsonArray>().size();
  for (JsonObject it : d["results"].as<JsonArray>()) {
    String an = it["artistName"] | "", cn = it["collectionName"] | "", tn = it["trackName"] | "";
    bool same_album = album.length() && name_match(cn, clean_title(album));
    bool exact_album = album.length() && norm_name(cn) == norm_name(clean_title(album));
    // coletânea / trilha sonora (ex.: "Grand Theft Auto VI: The Album"): o álbum é de "Various Artists",
    // não do artista da música -> aceita se o nome do álbum for exatamente o mesmo
    bool artist_ok = !artist.length() || name_match(an, first_artist(artist));
    if (!artist_ok && !(exact_album && is_compilation_artist(an))) continue;   // outro artista: só se for coletânea
    int sc = artist_ok ? 10 : 1;                   // o álbum do próprio artista sempre ganha da coletânea
    if (album.length() && !same_album) continue;   // o celular disse o álbum: só aceita esse álbum
    if (same_album) sc += 4;                       // (a mesma música existe em outros álbuns/coletâneas)
    if (title.length() && tn.length() && name_match(tn, clean_title(title))) sc += 2;
    if (sc > best_score) { best_score = sc; best = (const char*)(it["artworkUrl100"] | ""); }
  }
  best.replace("100x100bb", "240x240bb-90");   // já no tamanho da tela (240 px): fica nítida, sem reduzir
  if (LOG_DETALHADO) Serial.printf("[MÚSICA] iTunes (%s) \"%s\": %d resultado(s), %s\n", entity, term.c_str(), total_res,
                best.length() ? "achou" : "nenhum bate");
  if (!best.length()) {                            // mostra os 3 primeiros para eu ver por que não bateu
    int k = 0;
    for (JsonObject it : d["results"].as<JsonArray>()) {
      if (k++ >= 3) break;
      if (LOG_DETALHADO) Serial.printf("[MÚSICA]    - %s | %s | %s\n", (const char*)(it["artistName"] | "?"), (const char*)(it["collectionName"] | "?"),
                    (const char*)(it["trackName"] | "-"));
    }
  }
  return best;
}

// Deezer: busca de ÁLBUM (pega lançamentos e coletâneas que o iTunes ainda não tem).
static String deezer_album_pick(const String& album, const String& artist) {
  String body;
  if (!http_get_text("https://api.deezer.com/search/album?limit=15&q=" + url_encode(album), body)) return "";
  JsonDocument d(&g_psram_alloc);
  if (deserializeJson(d, body)) return "";
  String best;
  int n = 0;
  for (JsonObject it : d["data"].as<JsonArray>()) {
    n++;
    String t = it["title"] | "", an = it["artist"]["name"] | "";
    bool exact = norm_name(t) == norm_name(album);
    bool same_artist = name_match(an, artist);
    if (!(name_match(t, album) && same_artist) && !(exact && is_compilation_artist(an))) continue;
    best = (const char*)(it["cover_medium"] | "");
    if (same_artist) break;                         // do próprio artista: melhor resposta
  }
  best.replace("250x250", "240x240"); best.replace("-80-0-0", "-90-0-0");   // 240 px, qualidade 90
  if (LOG_DETALHADO) Serial.printf("[MÚSICA] Deezer álbum \"%s\": %d resultado(s), %s\n", album.c_str(), n, best.length() ? "achou" : "nenhum bate");
  return best;
}

// MusicBrainz: acha o álbum (release group) e devolve a capa de 250 px do Cover Art Archive.
static String caa_pick(const String& album, const String& artist) {
  String al = album, ar = artist;
  al.replace("\"", ""); ar.replace("\"", "");
  String q = "releasegroup:\"" + al + "\"" + (ar.length() ? " AND artist:\"" + ar + "\"" : String(""));
  String body;
  if (!http_get_text("https://musicbrainz.org/ws/2/release-group/?fmt=json&limit=5&query=" + url_encode(q), body)) return "";
  JsonDocument d(&g_psram_alloc);
  if (deserializeJson(d, body)) return "";
  for (JsonObject rg : d["release-groups"].as<JsonArray>()) {
    int score = rg["score"] | 0;
    String t = rg["title"] | "";
    if (score < 85 || !name_match(t, album)) continue;
    String id = rg["id"] | "";
    if (!id.length()) continue;
    Serial.printf("[MÚSICA] MusicBrainz: \"%s\" (score %d)\n", t.c_str(), score);
    return "https://coverartarchive.org/release-group/" + id + "/front-250";
  }
  Serial.printf("[MÚSICA] MusicBrainz \"%s\": nenhum bate\n", album.c_str());
  return "";
}

// Capa do álbum, grátis e sem chave. Só aceita resultado do MESMO artista (antes pegava o 1º da busca,
// e uma música com o mesmo nome de outro artista vinha com a capa errada).
//  1) iTunes por álbum (artista + álbum)  2) iTunes por música (artista + música)  3) Deezer (confere artista)
static int fetch_cover(const char* artist, const char* title, const char* album) {   // 1 ok, 0 não achou, -1 sem internet
  g_http_answers = 0;
  uint32_t key = cover_key(artist, (String(title) + "|" + album).c_str());
  uint32_t ver_at_start = g_cov_ver;
  if (cover_from_cache(key)) { if (LOG_DETALHADO) Serial.println("[MÚSICA] Capa (já salva)."); return 1; }
  unsigned long t_start = millis();
  String a = artist, t = clean_title(title), al = clean_title(album), fa = first_artist(a), art;
  if (al.length()) art = itunes_pick(fa + " " + al, "album", a, al, "");
  if (!art.length() && al.length()) art = itunes_pick(al, "album", a, al, "");   // só o álbum (coletâneas/trilhas)
  if (!art.length()) art = itunes_pick(fa + " " + t, "song", a, al, t);
  size_t n = 0;
  if (art.length()) {
    n = http_get_bin(art);
    if (n && jpeg_progressive(g_cov_buf, n)) {        // a tela não abre JPEG progressivo: pega em PNG
      art.replace(".jpg", ".png");
      n = http_get_bin(art);
    }
  }
  if (!n && al.length()) {                           // reserva 1: Deezer por álbum
    String u = deezer_album_pick(al, fa);
    if (u.length()) {
      n = http_get_bin(u);
      if (n && jpeg_progressive(g_cov_buf, n)) { Serial.println("[MÚSICA] Capa do Deezer é JPEG progressivo (a tela não abre)."); n = 0; }
    }
  }
  if (!n && al.length()) {                           // reserva 2: MusicBrainz + Cover Art Archive (aberto, sem chave)
    String u = caa_pick(al, fa);
    if (u.length()) {
      n = http_get_bin(u);
      if (n && jpeg_progressive(g_cov_buf, n)) { Serial.println("[MÚSICA] Capa do Cover Art Archive é JPEG progressivo."); n = 0; }
    }
  }
  if (!n) {                                          // reserva 3: Deezer por música (também confere o artista)
    String body;
    if (http_get_text("https://api.deezer.com/search?limit=15&q=" + url_encode(fa + " " + t + (al.length() ? " " + al : String(""))), body) ||
        http_get_text("https://api.deezer.com/search?limit=15&q=" + url_encode(fa + " " + t), body)) {
      JsonDocument d(&g_psram_alloc);
      if (!deserializeJson(d, body)) {
        String u;
        int best = 0;
        for (JsonObject it : d["data"].as<JsonArray>()) {
          bool same_album = al.length() && name_match(it["album"]["title"] | "", al);
          if (fa.length() && !name_match(it["artist"]["name"] | "", fa)) continue;   // busca por música: artista da faixa
          if (al.length() && !same_album) continue;   // só o álbum que o celular informou
          int sc = 1 + (same_album ? 4 : 0);
          if (sc > best) { best = sc; u = (const char*)(it["album"]["cover_medium"] | ""); }
        }
        if (u.length()) {
          u.replace("250x250", "240x240"); u.replace("-80-0-0", "-90-0-0");
          n = http_get_bin(u);
          if (n && jpeg_progressive(g_cov_buf, n)) n = 0;
        }
      }
    }
  }
  if (n) {
    cover_to_cache(key, g_cov_buf, n);
    if (g_cov_ver != ver_at_start) { Serial.println("[MÚSICA] Faixa mudou durante a busca; capa guardada."); return 1; }
    display_set_cover(g_cov_buf, n);
    Serial.printf("[MÚSICA] Capa carregada em %lu ms (%u bytes).\n", millis() - t_start, (unsigned)n);
    return 1;
  } else if (g_http_answers == 0) {                // nenhum site respondeu: é a internet, não a capa
    Serial.println("[MÚSICA] Capa: sem internet agora; tento de novo em 10 s.");
    return -1;
  } else {
    if (g_cov_ver == ver_at_start) display_set_cover(nullptr, 0);   // melhor sem capa do que a capa errada
    Serial.printf("[MÚSICA] Capa não encontrada para \"%s\" — %s (%s)\n", title, artist, album);
  }
  return 0;
}

// Duração da música quando o celular não manda (o fim aparecia "--:--"): iTunes, depois Deezer.
static uint32_t fetch_duration(const char* artist, const char* title) {
  String fa = first_artist(String(artist)), t = clean_title(title), body;
  if (http_get_text("https://itunes.apple.com/search?media=music&entity=song&limit=10&term=" + url_encode(fa + " " + t), body)) {
    JsonDocument d(&g_psram_alloc);
    if (!deserializeJson(d, body))
      for (JsonObject it : d["results"].as<JsonArray>())
        if (name_match(it["artistName"] | "", fa) && name_match(it["trackName"] | "", t)) {
          uint32_t ms = it["trackTimeMillis"] | 0;
          if (ms) return ms;
        }
  }
  if (http_get_text("https://api.deezer.com/search?limit=10&q=" + url_encode(fa + " " + t), body)) {
    JsonDocument d(&g_psram_alloc);
    if (!deserializeJson(d, body))
      for (JsonObject it : d["data"].as<JsonArray>())
        if (name_match(it["artist"]["name"] | "", fa) && name_match(it["title"] | "", t)) {
          uint32_t s2 = it["duration"] | 0;
          if (s2) return s2 * 1000;
        }
  }
  return 0;
}

// Clima: o S3 marca se a pergunta foi sobre o clima (a tela Clima vai abrir pelo toque, na tela touch).
static bool g_show_wx_after = false;
static String g_search_q;                        // pergunta para pesquisar no Google logo após a fala atual
static bool g_show_wx_after_fwd() { bool v = g_show_wx_after; g_show_wx_after = false; return v; }
static bool is_weather_question(String c) {
  c.toLowerCase();
  static const char* const forte[] = {"clima", "chuva", "chover", "choveu", "temperatura", "previsão", "previsao", "nublado",
                                      "garoa", "tempestade", "frio", "calor", "graus", " sol", "ensolarado", "umidade",
                                      "vento", "neve", "geada"};
  for (auto w : forte) if (c.indexOf(w) >= 0) return true;
  // "tempo" só conta quando é o do céu ("como está o tempo"), não hora/duração ("quanto tempo falta")
  if (c.indexOf("o tempo") >= 0 || c.indexOf("tempo hoje") >= 0 || c.indexOf("tempo amanh") >= 0) {
    static const char* const nao[] = {"quanto tempo", "tempo falta", "tempo livre", "minuto", "segundo", "hora", "tempo de"};
    for (auto w : nao) if (c.indexOf(w) >= 0) return false;
    return true;
  }
  return false;
}

// --------------------------- MICROFONE -------------------------------
void setup_i2s() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  cfg.sample_rate = SAMPLE_RATE;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = false;
  cfg.fixed_mclk = 0;

  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  pins.bck_io_num = I2S_SCK;
  pins.ws_io_num = I2S_WS;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = I2S_SD;

  esp_err_t e1 = i2s_driver_install(I2S_PORT, &cfg, 0, NULL);
  esp_err_t e2 = i2s_set_pin(I2S_PORT, &pins);
  if (e1 != ESP_OK || e2 != ESP_OK) Serial.printf("[S3] ERRO I2S: install=%d pin=%d\n", (int)e1, (int)e2);
}


// Filtro passa-altas (~80 Hz) + ganho automático: deixa a voz de longe com volume bom para o Whisper.
void normalize_audio(int16_t* b, size_t n) {
  if (n == 0) return;
  float prev_x = b[0], prev_y = 0;
  int32_t peak = 1;
  for (size_t i = 0; i < n; i++) {
    float x = b[i];
    float y = 0.97f * (prev_y + x - prev_x);
    prev_x = x;
    prev_y = y;
    int32_t v = (int32_t)y;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    b[i] = (int16_t)v;
    int32_t a = v < 0 ? -v : v;
    if (a > peak) peak = a;
  }
  float g = (float)NORM_TARGET / (float)peak;
  if (g > NORM_MAX_GAIN) g = NORM_MAX_GAIN;
  if (g <= 1.05f) return;
  for (size_t i = 0; i < n; i++) {
    int32_t v = (int32_t)(b[i] * g);
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    b[i] = (int16_t)v;
  }
}



// Grava o comando até a pessoa parar de falar.
// Retorna 1 = gravou fala, 0 = ninguém falou, -1 = erro no microfone.
int record_command(size_t &out_bytes, uint32_t start_timeout_ms = VAD_START_TIMEOUT_MS) {
  static int32_t chunk[256];
  const size_t cap = AUDIO_BYTES_MAX / 2;                              // capacidade em amostras
  const size_t preroll = (size_t)SAMPLE_RATE * VAD_PREROLL_MS / 1000;
  const size_t tail = (size_t)SAMPLE_RATE * VAD_TAIL_MS / 1000;
  size_t bytes = 0, got = 0, last_voice_end = 0;
  bool speaking = false;
  int voice_run = 0, blocks = 0, voiced = 0, strong = 0;
  unsigned long speak_t0 = 0;
  float peak = 0, ema = -1.0f, noise = 1e9f, thr = VAD_RMS;
  const char* motivo = "limite de tempo";
  unsigned long t0 = millis(), last_voice_ms = 0;
  out_bytes = 0;

  // descarta o que ficou no DMA (bipe do WROOM)
  for (;;) {
    bytes = 0;
    i2s_read(I2S_PORT, chunk, sizeof(chunk), &bytes, 0);
    if (bytes == 0) break;
  }

  while (got + 256 <= cap) {
    bytes = 0;
    esp_err_t err = i2s_read(I2S_PORT, chunk, sizeof(chunk), &bytes, pdMS_TO_TICKS(500));
    if (err != ESP_OK || bytes == 0) {
      Serial.printf("[S3] Falha na leitura do microfone (err=%d)\n", (int)err);
      return -1;
    }
    size_t n = bytes / 4;

    int64_t sum = 0;
    for (size_t i = 0; i < n; i++) {
      int32_t s = chunk[i] >> MIC_SHIFT;
      if (s > 32767) s = 32767;
      if (s < -32768) s = -32768;
      mic_buffer[got + i] = (int16_t)s;
      sum += s;
    }
    int32_t mean = (int32_t)(sum / (int64_t)n);
    int64_t sq = 0;
    for (size_t i = 0; i < n; i++) {
      int32_t v = (int32_t)mic_buffer[got + i] - mean;
      sq += (int64_t)v * v;
    }
    float brms = sqrtf((float)sq / (float)n);
    display_set_level(brms / 2500.0f);           // sonar da tela reage à voz
    got += n;
    blocks++;
    if (g_rec_speaking) g_rec_got = got;         // a tarefa de envio já pode mandar até aqui

    // ruído de fundo = menor RMS suavizado já visto; limiar adaptativo
    ema = (ema < 0) ? brms : (ema * 0.7f + brms * 0.3f);
    if (blocks >= 4 && ema < noise) noise = ema;
    if (brms > peak) peak = brms;
    // Dois limiares: para COMEÇAR/contar fala só o ruído de fundo importa; o "% do pico" vale só para
    // achar o FIM (antes ele subia o limiar no meio da frase e "que horas são" virava "ninguém falou").
    bool longe = g_min_voice_ms > VAD_MIN_VOICE_MS;   // chamada fraca (de longe): voz chega bem mais baixa
    float thr_start = longe ? 300.0f : VAD_RMS;
    float fator = longe ? 1.4f : VAD_NOISE_FACTOR;
    if (noise < 1e8f && noise * fator > thr_start) thr_start = noise * fator;
    thr = thr_start;
    if (speaking && peak * VAD_PEAK_FRACTION > thr) thr = peak * VAD_PEAK_FRACTION;
    if (speaking && noise < 1e8f && noise * 2.0f > thr) thr = noise * 2.0f;   // fim: ruído da sala não segura a tela "Ouvindo"

    bool voice = brms >= thr;
    if (speaking && brms >= thr_start) voiced++;    // conta voz (para separar fala de estalo)
    if (speaking && noise < 1e8f && brms >= noise * 2.5f) strong++;   // voz de verdade (bem acima do ruído)
    if (speaking && millis() - speak_t0 > 2500 && strong * 16 < 300) {   // 2,5 s "falando" e quase nada forte: era ruído
      Serial.printf("[S3] Só ruído depois do bipe (ruído=%.0f, pico=%.0f); voltando.\n", noise, peak);
      return 0;
    }

    if (!speaking) {
      voice_run = (brms >= thr_start && blocks >= VAD_WARMUP_BLOCKS) ? voice_run + 1 : 0;
      if (voice_run >= VAD_START_BLOCKS) {
        speaking = true;
        speak_t0 = millis();
        last_voice_ms = millis();
        last_voice_end = got;
        g_rec_got = got;
        g_rec_speaking = true;                   // daqui pra frente o início do buffer não muda mais
      } else {
        if (got > preroll) {                       // mantém só os últimos 400 ms antes da fala
          memmove(mic_buffer, mic_buffer + (got - preroll), preroll * 2);
          got = preroll;
        }
        if (millis() - t0 > start_timeout_ms) {
          if (start_timeout_ms == VAD_START_TIMEOUT_MS) Serial.printf("[S3] Ninguém falou após o bipe (ruído=%.0f, pico=%.0f, limiar=%.0f).\n", noise, peak, thr);
          return 0;
        }
      }
    } else if (voice) {
      last_voice_ms = millis();
      last_voice_end = got;
    } else if (millis() - last_voice_ms >= (millis() - speak_t0 < VAD_INI_MS ? VAD_END_SILENCE_INI : VAD_END_SILENCE_MS)) {
      motivo = "silêncio";
      break;
    }
  }

  int voiced_ms = (voiced + VAD_START_BLOCKS) * 256 * 1000 / SAMPLE_RATE;
  if (voiced_ms < g_min_voice_ms) {            // só um estalo/ruído: não manda nada para a IA
    Serial.printf("[S3] Só ruído após o bipe (%d ms de voz); voltando.\n", voiced_ms);
    return 0;
  }
  size_t end = last_voice_end + tail;
  if (end > got) end = got;
  out_bytes = end * 2;
  if (LOG_DETALHADO) Serial.printf("[S3] Comando gravado: %.1f s (fim por %s, ruído=%.0f, pico=%.0f, limiar=%.0f)\n",
                (float)end / (float)SAMPLE_RATE, motivo, noise, peak, thr);
  return 1;
}

// ------------------------------ GROQ ---------------------------------
static void put16(uint8_t* b, int off, uint16_t v) { b[off] = v & 0xFF; b[off + 1] = (v >> 8) & 0xFF; }
static void put32(uint8_t* b, int off, uint32_t v) {
  b[off] = v & 0xFF; b[off + 1] = (v >> 8) & 0xFF; b[off + 2] = (v >> 16) & 0xFF; b[off + 3] = (v >> 24) & 0xFF;
}
void make_wav_header(uint8_t* h, uint32_t audio_len) {
  memcpy(h, "RIFF", 4);      put32(h, 4, audio_len + 36);
  memcpy(h + 8, "WAVEfmt ", 8);
  put32(h, 16, 16); put16(h, 20, 1); put16(h, 22, 1);
  put32(h, 24, SAMPLE_RATE); put32(h, 28, SAMPLE_RATE * 2);
  put16(h, 32, 2); put16(h, 34, 16);
  memcpy(h + 36, "data", 4); put32(h, 40, audio_len);
}

static const char* const GROQ_MODELS[] = { "whisper-large-v3-turbo", "whisper-large-v3" };   // cotas diárias separadas
static int g_groq_model = 0;
static unsigned long g_groq_calls = 0;          // transcrições desde que ligou

static const char* g_stt_prompt = nullptr;

// Groq Whisper: só reserva, quando a conexão com o Gemini Live falha (a fala vira texto por aqui).
String transcribe_with_groq(size_t audio_len, int depth = 0) {
  int16_t* pcm = mic_buffer;
  uint8_t* sb = stt_body;
  if (!ensure_wifi()) return "";
  const String boundary = "----ESP32Boundary7MA4YWxkTrZu0gW";

  String head = "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"model\"\r\n\r\n";
  head += GROQ_MODELS[g_groq_model];
  head += "\r\n--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"language\"\r\n\r\npt\r\n";
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"temperature\"\r\n\r\n0\r\n";
  if (g_stt_prompt) {                                   // dica de vocabulário para o Whisper (ex.: "Voyager")
    head += "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"prompt\"\r\n\r\n";
    head += g_stt_prompt;
    head += "\r\n";
  }
  head += "--" + boundary + "\r\n";
  head += "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n";
  head += "Content-Type: audio/wav\r\n\r\n";
  String tail = "\r\n--" + boundary + "--\r\n";

  size_t total_len = head.length() + 44 + audio_len + tail.length();
  if (total_len > STT_BODY_MAX) { Serial.println("[S3] Corpo STT grande demais."); return ""; }

  normalize_audio(pcm, audio_len / 2);

  size_t off = 0;
  memcpy(sb + off, head.c_str(), head.length());           off += head.length();
  make_wav_header(sb + off, (uint32_t)audio_len);          off += 44;
  memcpy(sb + off, pcm, audio_len);                 off += audio_len;
  memcpy(sb + off, tail.c_str(), tail.length());           off += tail.length();

  String transcricao = "";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(15000);
  http.setReuse(false);

  if (!http.begin(client, GROQ_URL)) { Serial.println("[S3] Groq: begin falhou"); return ""; }
  http.addHeader("Authorization", String("Bearer ") + GROQ_API_KEY);
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);

  int code = http.POST(sb, off);
  if (code < 0) {                 // DNS/conexão: tenta de novo uma vez
    http.end();
    delay(300);
    if (http.begin(client, GROQ_URL)) {
      http.addHeader("Authorization", String("Bearer ") + GROQ_API_KEY);
      http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
      code = http.POST(sb, off);
    }
  }
  if (code == 200) {
    JsonDocument doc(&g_psram_alloc);
    DeserializationError err = deserializeJson(doc, http.getString());
    if (!err) {
      transcricao = String((const char*)(doc["text"] | ""));
      transcricao.trim();
    } else {
      Serial.printf("[S3] Groq: JSON inválido (%s)\n", err.c_str());
    }
  } else {
    String body = (code > 0) ? http.getString() : String(HTTPClient::errorToString(code));
    Serial.printf("[S3] Groq HTTP %d (%s): %.160s\n", code, GROQ_MODELS[g_groq_model], body.c_str());
    if (code == 429 && depth == 0) {             // cota esgotada: troca para o outro modelo e tenta de novo
      http.end();
      g_groq_model = (g_groq_model + 1) % 2;
      Serial.printf("[S3] Groq: trocando para %s (cota separada).\n", GROQ_MODELS[g_groq_model]);
      return transcribe_with_groq(audio_len, 1);
    }
  }
  g_groq_calls++;
  http.end();
  return transcricao;
}

// ----------------------- UTILITÁRIOS DE TEXTO ------------------------
int count_letters(const String& t) {
  int n = 0;
  for (size_t i = 0; i < t.length(); i++) {
    uint8_t c = (uint8_t)t[i];
    if (isalpha(c) || c >= 0xC3) n++;
  }
  return n;
}

// Texto em outro alfabeto (russo, japonês, árabe...): o Gemini "ouviu" música ou ruído, não você.
static bool is_foreign_script(const String& t) {
  for (size_t i = 0; i < t.length(); i++) {
    uint8_t c = (uint8_t)t[i];
    if ((c >= 0xCD && c <= 0xDF) || c == 0xE0 || (c >= 0xE3 && c <= 0xED)) return true;   // grego, cirílico, árabe, hindi, CJK, coreano
    // (0xC2/0xC3 = acentos do português; 0xE2 = aspas e reticências: continuam valendo)
  }
  return false;
}
// Outra língua com o alfabeto latino (inglês, espanhol, francês...): é música ou TV, não o usuário (ele só fala PT-BR).
// Conta palavras que não existem em português; pedido de música ("toca you are my...") passa.
static bool is_foreign_latin(String t) {
  t.toLowerCase();
  if (t.indexOf("toca") >= 0 || t.indexOf("músic") >= 0 || t.indexOf("musica") >= 0 || t.indexOf("coloca") >= 0 ||
      t.indexOf("bota ") >= 0 || t.indexOf("voyager") >= 0) return false;
  int est = 0, tot = 0;
  if (t.indexOf("ñ") >= 0 || t.indexOf("¿") >= 0 || t.indexOf("¡") >= 0) est += 2;
  for (size_t i = 0; i < t.length(); i++) { char c = t[i]; if (c == ',' || c == '.' || c == '!' || c == '?' || c == ';' || c == ':' || c == '"') t[i] = ' '; }
  t = " " + t + " ";
  static const char* const W[] = {
    "the","you","is","what","and","are","this","that","it's","i'm","my","don't","yeah","baby","love","know","with","your","i","we",
    "el","es","qué","cómo","y","pero","muy","hola","gracias","yo","tengo","quiero","puedo","usted","soy","eres","hay","los","las",
    "je","les","c'est","est","vous","moi","oui","avec","très","il","elle","nous","pour","dans","une"};
  int i = 0;
  while (i < (int)t.length()) {
    while (i < (int)t.length() && t[i] == ' ') i++;
    int j = i; while (j < (int)t.length() && t[j] != ' ') j++;
    if (j > i) { String w = t.substring(i, j); tot++; for (const char* x : W) if (w == x) { est++; break; } }
    i = j;
  }
  return est >= 2 && est * 10 >= tot * 4;        // 2+ palavras estrangeiras e 40%+ da frase
}
bool is_hallucination(String t) {
  if (is_foreign_script(t) || is_foreign_latin(t)) return true;
  t.toLowerCase();
  t.trim();
  {                                              // respostas curtas de verdade ("não", "no.", "sim") não são ruído
    String k = t; k.replace(".", ""); k.replace("!", ""); k.replace(",", ""); k.trim();
    if (k == "no" || k == "não" || k == "nao" || k == "sim" || k == "ok" || k == "si" || k == "sí") return false;
  }
  if (count_letters(t) < 3) return true;
  if (t.indexOf("amara.org") >= 0 || t.indexOf("legendas pela comunidade") >= 0) return true;
  static const char* const lixo[] = {"obrigado", "obrigada", "tchau", "valeu", "amém", "por favor", "inscreva-se"};
  for (size_t i = 0; i < sizeof(lixo) / sizeof(lixo[0]); i++) {
    const char* l = lixo[i];
    if (t.indexOf(l) >= 0 && t.length() <= strlen(l) + 4) return true;
  }
  return false;
}

String strip_leading(String s) {
  while (s.length() > 0) {
    char c = s[0];
    if (c == ' ' || c == ',' || c == '.' || c == '!' || c == '?' || c == ':' || c == ';' || c == '-') s.remove(0, 1);
    else break;
  }
  s.trim();
  return s;
}

// Remove markdown, emojis e quebras de linha; limita o tamanho.
String sanitize_for_tts(const String& in) {
  String out;
  out.reserve(in.length());
  size_t i = 0, n = in.length();
  while (i < n) {
    uint8_t c = (uint8_t)in[i];
    if (c >= 0xF0) { i += 4; continue; }   // emoji (4 bytes UTF-8)
    if (c == '*' || c == '#' || c == '_' || c == '`' || c == '~' || c == '|' || c == '>') { i++; continue; }
    if (c == '\n' || c == '\r' || c == '\t') { out += ' '; i++; continue; }
    out += (char)c;
    i++;
  }
  out.trim();
  while (out.indexOf("  ") >= 0) out.replace("  ", " ");
  if (out.length() > TTS_MAX_CHARS) {
    int cut = out.lastIndexOf(' ', TTS_MAX_CHARS);
    if (cut < 50) {
      cut = TTS_MAX_CHARS;
      while (cut > 0 && (((uint8_t)out[cut]) & 0xC0) == 0x80) cut--;   // não cortar no meio de um caractere UTF-8
    }
    out = out.substring(0, cut);
  }
  return out;
}


// ------------------------ HORA (NTP) E CLIMA -------------------------
static const char* const DIAS[]  = {"domingo", "segunda-feira", "terça-feira", "quarta-feira",
                                    "quinta-feira", "sexta-feira", "sábado"};
static const char* const MESES[] = {"janeiro", "fevereiro", "março", "abril", "maio", "junho", "julho",
                                    "agosto", "setembro", "outubro", "novembro", "dezembro"};

bool get_now(struct tm& t) {
  if (!getLocalTime(&t, 50)) return false;
  return t.tm_year + 1900 >= 2024;               // ainda não sincronizou se o ano estiver errado
}

String date_phrase(const struct tm& t) {
  return String(DIAS[t.tm_wday]) + ", " + t.tm_mday + " de " + MESES[t.tm_mon] + " de " + (t.tm_year + 1900);
}

String time_phrase(const struct tm& t) {
  String s = String(t.tm_hour) + (t.tm_hour == 1 ? " hora" : " horas");
  if (t.tm_min > 0) s += String(" e ") + t.tm_min + (t.tm_min == 1 ? " minuto" : " minutos");
  return s;
}

#define WX_DAYS 16                                // previsão diária da Open-Meteo (máximo 16 dias)
struct Weather {
  bool ok = false;
  unsigned long at = 0;
  float temp = 0, feels = 0, wind = 0, precip = 0;
  int hum = 0, code = -1;
  int ndays = 0;                                 // dias de previsão recebidos (até WX_DAYS)
  float tmax[WX_DAYS] = {0}, tmin[WX_DAYS] = {0};
  int pop[WX_DAYS] = {0}, dcode[WX_DAYS] = {0};
  char label[WX_DAYS][24] = {{0}};               // "segunda-feira 16/11"
  float per[2][3] = {{0, 0, 0}, {0, 0, 0}};      // [hoje/amanhã][manhã/tarde/noite], média em °C
};
static const char* const PERIODOS[] = {"manhã", "tarde", "noite"};
static Weather wx;

const char* wmo_text(int c) {
  if (c == 0) return "céu limpo";
  if (c == 1) return "céu predominantemente limpo";
  if (c == 2) return "parcialmente nublado";
  if (c == 3) return "nublado";
  if (c == 45 || c == 48) return "com neblina";
  if (c >= 51 && c <= 57) return "com garoa";
  if (c == 61 || c == 66) return "com chuva fraca";
  if (c == 63) return "com chuva moderada";
  if (c == 65 || c == 67) return "com chuva forte";
  if (c >= 71 && c <= 77) return "com neve";
  if (c >= 80 && c <= 82) return "com pancadas de chuva";
  if (c >= 95) return "com trovoadas";
  return "com tempo indefinido";
}

static const char* wx_resumo(int c) {           // condição curta para o resumo da tela Clima
  if (c <= 0) return "Céu limpo";
  if (c == 1) return "Poucas nuvens";
  if (c == 2) return "Parc. nublado";
  if (c == 3) return "Nublado";
  if (c == 45 || c == 48) return "Neblina";
  if (c >= 51 && c <= 57) return "Garoa";
  if ((c >= 61 && c <= 67) || (c >= 80 && c <= 82)) return "Chuva";
  if ((c >= 71 && c <= 77) || c == 85 || c == 86) return "Neve";
  if (c >= 95) return "Tempestade";
  return "Tempo variável";
}
static void mem_report(const char* tag) {
  Serial.printf("[MEM] %s RAM interna: livre %u KB (mínimo desde o boot %u KB, maior bloco %u KB) | PSRAM: livre %u KB de %u KB (mínimo %u KB)\n",
                tag,
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024),
                (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024));
}
static void mem_task(void*) {
  for (int k = 1;; k++) {
    vTaskDelay(pdMS_TO_TICKS(30000));
    if (LOG_DETALHADO || heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 40 * 1024) mem_report("");   // só mostra se estiver pouca RAM
    if (LOG_DETALHADO && k % 20 == 2) {                           // 1 min depois do boot e a cada 10 min: folga mínima da pilha de cada tarefa
      String l = "[MEM] pilha livre (mínimo):";
      for (const char* n : {"loopTask", "tela", "clima", "memoria", "voz_envio", "live_srch"}) {
        TaskHandle_t h = xTaskGetHandle(n);
        if (h) l += String(" ") + n + " " + (unsigned)uxTaskGetStackHighWaterMark(h) + " B";
      }
      Serial.println(l);
    }
  }
}
static const char* reset_motivo() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "ligou na energia";
    case ESP_RST_SW:       return "reinício pelo programa";
    case ESP_RST_PANIC:    return "TRAVOU (erro/exceção)";
    case ESP_RST_INT_WDT:  return "TRAVOU (watchdog de interrupção)";
    case ESP_RST_TASK_WDT: return "TRAVOU (watchdog de tarefa)";
    case ESP_RST_WDT:      return "TRAVOU (watchdog)";
    case ESP_RST_BROWNOUT: return "QUEDA DE TENSÃO (fonte/cabo fraco)";
    case ESP_RST_DEEPSLEEP:return "acordou do sono";
    case ESP_RST_EXT:      return "botão/pino de reset";
    default:               return "desconhecido";
  }
}
// "Agora" de verdade: observação da estação de aeroporto mais próxima (METAR, aviationweather.gov, grátis).
// O Open-Meteo dá a PREVISÃO do modelo para a hora atual (errava: 24° e nublado com 22° e chuva leve lá fora).
// Vale para qualquer cidade: procura estações num raio de ~45 km, com altitude parecida (até 250 m de diferença)
// e observação de menos de 90 min; usa a mais próxima. Sem nenhuma: fica com o Open-Meteo.
static bool metar_now(float elev_cidade, int nuv_modelo) {
  float la = g_lat.toFloat(), lo = g_lon.toFloat();
  if (la == 0 && lo == 0) return false;
  char url[160];
  snprintf(url, sizeof(url), "https://aviationweather.gov/api/data/metar?format=json&bbox=%.2f,%.2f,%.2f,%.2f",
           la - 0.4f, lo - 0.45f, la + 0.4f, lo + 0.45f);
  String body;
  if (!http_get_text(String(url), body)) { Serial.println("[S3] Clima agora: aeroportos fora do ar; uso a previsão (Open-Meteo)."); return false; }
  JsonDocument d(&g_psram_alloc);
  if (deserializeJson(d, body) || !d.is<JsonArray>()) {
    Serial.printf("[S3] Clima agora: resposta estranha dos aeroportos (%u bytes): %.60s\n", (unsigned)body.length(), body.c_str());
    return false;
  }
  time_t now = time(nullptr);
  if (now < 1700000000) { struct tm tmx; getLocalTime(&tmx, 4000); now = time(nullptr); }   // logo depois do boot o relógio ainda não sincronizou
  if (now < 1700000000) { Serial.println("[S3] Clima agora: relógio ainda sem hora; tento na próxima."); return false; }
  JsonObject m; float best = 1e9f;
  int n_tot = 0, n_velha = 0, n_alt = 0; long mais_nova = -1;
  for (JsonObject o : d.as<JsonArray>()) {
    n_tot++;
    time_t obs = o["obsTime"] | 0;
    if (obs && (mais_nova < 0 || now - obs < mais_nova)) mais_nova = now - obs;
    if (!obs || now - obs > 90 * 60) { n_velha++; continue; }   // sem temperatura ainda vale para a condição (chuva, nuvens)
    if (elev_cidade > -500 && fabsf((o["elev"] | 0.0f) - elev_cidade) > 250) { n_alt++; continue; }   // serra x vale: temperatura diferente
    float dla = (o["lat"] | 0.0f) - la, dlo = ((o["lon"] | 0.0f) - lo) * cosf(la * 0.01745f);
    float km = sqrtf(dla * dla + dlo * dlo) * 111.0f;
    if (km < best && km <= 45) { best = km; m = o; }
  }
  if (m.isNull()) {
    Serial.printf("[S3] Clima agora: nenhuma estação serve (%d no raio, %d sem dado recente, %d com altitude diferente de %.0f m; "
                  "medição mais nova de %ld min atrás); uso a previsão.\n", n_tot, n_velha, n_alt, elev_cidade, mais_nova < 0 ? -1L : mais_nova / 60);
    return false;
  }
  time_t obs = m["obsTime"] | 0;
  bool tem_t = !m["temp"].isNull();
  float t = tem_t ? (m["temp"] | 0.0f) : wx.temp;
  if (!tem_t) {                                                          // "24///" (sem ponto de orvalho): a API zera a temperatura; lê do boletim
    String raw = String(" ") + (const char*)(m["rawOb"] | "") + " ";
    for (int i = 0; i + 5 < (int)raw.length(); i++) {
      if (raw[i] != ' ') continue;
      int j = i + 1; bool neg = raw[j] == 'M'; if (neg) j++;
      if (j + 2 < (int)raw.length() && isdigit(raw[j]) && isdigit(raw[j + 1]) && raw[j + 2] == '/' &&
          (raw.substring(j + 3, j + 5) == "//" || isdigit(raw[j + 3]) || raw[j + 3] == 'M')) {
        t = (raw[j] - '0') * 10 + (raw[j + 1] - '0'); if (neg) t = -t;
        tem_t = true; wx.temp = t;
        break;
      }
    }
  }
  if (tem_t) {
    wx.temp = t;
    if (!m["dewp"].isNull()) {
      float td = m["dewp"] | t;
      wx.hum = (int)lroundf(100.0f * expf(17.625f * td / (243.04f + td)) / expf(17.625f * t / (243.04f + t)));   // umidade (Magnus)
    }
  }
  if (!m["wspd"].isNull()) wx.wind = (m["wspd"] | 0.0f) * 1.852f;   // nós -> km/h
  String w = m["wxString"] | "";
  int code = -1;
  if (w.indexOf("TS") >= 0) code = 95;                                  // trovoada
  else if (w.indexOf("SHRA") >= 0) code = w.startsWith("-") ? 80 : (w.startsWith("+") ? 82 : 81);   // pancadas
  else if (w.indexOf("RA") >= 0) code = w.startsWith("-") ? 61 : (w.startsWith("+") ? 65 : 63);     // chuva
  else if (w.indexOf("DZ") >= 0) code = w.startsWith("-") ? 51 : 53;     // garoa
  else if (w.indexOf("SN") >= 0) code = 71;                              // neve
  else if (w.indexOf("FG") >= 0) code = 45;                              // neblina
  const char* fonte_nuv = "";
  if (code < 0) {                                                        // sem tempo significativo: pelas nuvens
    int pior = 0;                                                        // 0 céu limpo .. 4 encoberto
    bool viu = false;                                                    // a estação informou nuvens de verdade (ou céu limpo de verdade)?
    for (JsonObject c : m["clouds"].as<JsonArray>()) {
      String cv = c["cover"] | "";
      int n = cv == "FEW" ? 1 : cv == "SCT" ? 2 : cv == "BKN" ? 3 : (cv == "OVC" || cv == "OVX") ? 4 : 0;
      if (n > 0 || cv == "SKC") viu = true;                             // CAVOK NÃO é céu limpo: só "nada abaixo de 1500 m"
      if (n > pior) pior = n;
    }
    if (viu) code = pior <= 0 ? 0 : pior == 1 ? 1 : pior == 2 ? 2 : 3;
    else {                                                               // automática sem sensor de nuvens (NCD/CLR/vazio): não dá para dizer "céu limpo"
      int nv = nuv_modelo;                                               // sem chuva (a estação confirma), nuvens pelo modelo
      code = nv < 0 ? 2 : nv < 20 ? 0 : nv < 50 ? 1 : nv < 85 ? 2 : 3;
      fonte_nuv = " (nuvens da previsão)";
    }
  }
  wx.code = code;
  wx.precip = (code >= 51 && code <= 82) || code >= 95 ? 0.5f : 0.0f;
  Serial.printf("[S3] Clima agora: estação %s (%.0f km, há %d min): %.0f°%s, %s%s\n", (const char*)(m["icaoId"] | "?"), best,
                (int)((now - obs) / 60), t, tem_t ? "" : " (temperatura da previsão)", wmo_text(code), fonte_nuv);
  Serial.printf("[S3]   boletim: %s\n", (const char*)(m["rawOb"] | "?"));
  return true;
}

static bool update_weather_impl(bool force) {
  if (!force && wx.ok && millis() - wx.at < WEATHER_CACHE_MS) return true;
  if (!ensure_wifi()) return wx.ok;

  String url = String("https://api.open-meteo.com/v1/forecast?latitude=") + g_lat + "&longitude=" + g_lon +
               "&current=temperature_2m,apparent_temperature,relative_humidity_2m,precipitation,weather_code,wind_speed_10m,is_day,cloud_cover"
               "&hourly=temperature_2m,weather_code,precipitation_probability,is_day"
               "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max,precipitation_sum,weather_code,"
               "wind_speed_10m_max,sunrise,sunset"
               "&timezone=America%2FSao_Paulo&forecast_days=16";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(6000);
  http.setTimeout(8000);
  http.useHTTP10(true);                          // resposta sem "chunked": dá para ler direto do fluxo
  if (!http.begin(client, url)) return wx.ok;
  int code = http.GET();
  if (code != 200) {
    Serial.printf("[S3] Open-Meteo HTTP %d\n", code);
    http.end();
    return wx.ok;
  }
  // Lê o JSON direto da conexão para a PSRAM (sem guardar a resposta inteira numa String na RAM interna)
  // e descarta o que não usamos (horários de cada hora).
  JsonDocument flt;
  flt["current"] = true; flt["daily"] = true; flt["elevation"] = true;
  flt["hourly"]["temperature_2m"] = true; flt["hourly"]["weather_code"] = true;
  flt["hourly"]["precipitation_probability"] = true; flt["hourly"]["is_day"] = true;
  JsonDocument d(&g_psram_alloc);
  DeserializationError err = deserializeJson(d, http.getStream(), DeserializationOption::Filter(flt));
  http.end();
  if (err) { Serial.printf("[S3] Open-Meteo: JSON inválido (%s)\n", err.c_str()); return wx.ok; }

  wx.temp   = d["current"]["temperature_2m"] | 0.0f;
  wx.feels  = d["current"]["apparent_temperature"] | 0.0f;
  wx.hum    = d["current"]["relative_humidity_2m"] | 0;
  wx.precip = d["current"]["precipitation"] | 0.0f;
  wx.code   = d["current"]["weather_code"] | -1;
  wx.wind   = d["current"]["wind_speed_10m"] | 0.0f;
  {                                              // o modelo às vezes diz "garoa/chuva" sem chover nada: usa as nuvens
    int c = wx.code, nuv = d["current"]["cloud_cover"] | -1;
    bool chuva = (c >= 51 && c <= 67) || (c >= 80 && c <= 82) || c >= 95;   // trovoada "de previsão" sem chuva nenhuma também
    if (chuva && wx.precip < 0.1f && nuv >= 0) {
      wx.code = nuv < 20 ? 0 : nuv < 50 ? 1 : nuv < 85 ? 2 : 3;
      if (LOG_DETALHADO) Serial.printf("[S3] Clima: modelo disse código %d mas chuva 0 mm (nuvens %d%%): mostro \"%s\"\n", c, nuv, wmo_text(wx.code));
    }
  }
  if (!metar_now(d["elevation"] | -1000.0f, d["current"]["cloud_cover"] | -1) && LOG_DETALHADO) Serial.println("[S3] Clima agora: sem observação recente do aeroporto; uso o Open-Meteo.");
  JsonArray days = d["daily"]["time"].as<JsonArray>();
  wx.ndays = 0;
  for (int i = 0; i < WX_DAYS && i < (int)days.size(); i++) {
    wx.tmax[i]  = d["daily"]["temperature_2m_max"][i] | 0.0f;
    wx.tmin[i]  = d["daily"]["temperature_2m_min"][i] | 0.0f;
    wx.pop[i]   = d["daily"]["precipitation_probability_max"][i] | 0;
    {                                            // "100% de chance" com 0 mm previstos (erro do modelo): no máximo 20%
      float mm = d["daily"]["precipitation_sum"][i] | -1.0f;
      if (mm >= 0 && mm < 0.3f && wx.pop[i] > 20) wx.pop[i] = 20;
    }
    wx.dcode[i] = d["daily"]["weather_code"][i] | -1;
    int y = 0, mo = 0, dd = 0;                   // "2026-11-16" -> "segunda-feira 16/11"
    sscanf((const char*)(days[i] | ""), "%d-%d-%d", &y, &mo, &dd);
    struct tm t = {};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = dd; t.tm_hour = 12;
    mktime(&t);
    snprintf(wx.label[i], sizeof(wx.label[i]), "%s %02d/%02d", DIAS[t.tm_wday], dd, mo);
    wx.ndays++;
  }
  // médias por período: manhã 6-11h, tarde 12-17h, noite 18-23h
  JsonArray hr = d["hourly"]["temperature_2m"].as<JsonArray>();
  for (int day = 0; day < 2; day++)
    for (int pi = 0; pi < 3; pi++) {
      float s = 0;
      int n = 0;
      for (int h = 6 + pi * 6; h < 12 + pi * 6; h++) {
        size_t i = day * 24 + h;
        if (i < hr.size()) { s += hr[i].as<float>(); n++; }
      }
      wx.per[day][pi] = n ? s / n : 0;
    }
  wx.ok = true;
  wx.at = millis();
  display_set_weather((int)lroundf(wx.temp), wmo_text(wx.code));
  {                                              // tela Clima: hoje + próximos 4 dias
    static const char* DS[] = {"dom", "seg", "ter", "qua", "qui", "sex", "sáb"};
    WxDay dd[4];
    int n = 0;
    for (int i = 1; i < wx.ndays && n < 4; i++, n++) {
      int wd = -1, md = 0;
      for (int k = 0; k < 7; k++) if (strncmp(wx.label[i], DIAS[k], strlen(DIAS[k])) == 0) wd = k;
      const char* sp = strrchr(wx.label[i], ' ');
      if (sp) md = atoi(sp + 1);
      snprintf(dd[n].dia, sizeof(dd[n].dia), "%s %d", wd >= 0 ? DS[wd] : "", md);
      dd[n].max = (int)lroundf(wx.tmax[i]); dd[n].min = (int)lroundf(wx.tmin[i]);
      dd[n].pop = wx.pop[i]; dd[n].code = wx.dcode[i];
    }
    display_set_forecast(wx.code, (int)lroundf(wx.tmax[0]), (int)lroundf(wx.tmin[0]), wx.pop[0], dd, n);
  }
  display_set_is_day((d["current"]["is_day"] | 1) != 0);   // à noite a tela mostra a lua
  {                                              // tela Clima: próximas 6 horas (+ pôr/nascer do sol) e resumo
    JsonArray ht = d["hourly"]["temperature_2m"].as<JsonArray>();
    JsonArray hc = d["hourly"]["weather_code"].as<JsonArray>();
    JsonArray hp = d["hourly"]["precipitation_probability"].as<JsonArray>();
    JsonArray hd = d["hourly"]["is_day"].as<JsonArray>();
    // hora local vem da própria resposta ("current.time" = "2026-12-05T11:00"), não depende do relógio já ter sincronizado
    const char* ct = d["current"]["time"] | "";
    struct tm now = {};
    bool ok_t = strlen(ct) >= 16;
    if (ok_t) { now.tm_hour = atoi(ct + 11); now.tm_min = atoi(ct + 14); }
    else ok_t = getLocalTime(&now, 0);
    if (LOG_DETALHADO) Serial.printf("[S3] Clima: horas %s (hora %02d:%02d, %u valores)\n", ok_t && ht.size() > 30 ? "ok" : "FALTANDO", now.tm_hour, now.tm_min, (unsigned)ht.size());
    if (ok_t && ht.size() > 30) {
      int h0 = now.tm_hour;                      // índice da hora atual (o dia 0 começa à meia-noite local)
      float nowh = now.tm_hour + now.tm_min / 60.0f;
      auto hm = [](const char* iso) -> float {   // "2026-12-05T19:49" -> 19.82
        if (!iso || strlen(iso) < 16) return -1;
        return atoi(iso + 11) + atoi(iso + 14) / 60.0f;
      };
      float sset = hm(d["daily"]["sunset"][0] | ""), srise1 = hm(d["daily"]["sunrise"][1] | ""), srise0 = hm(d["daily"]["sunrise"][0] | "");
      WxHour hh[6];
      int n = 0;
      for (int k = 0; n < 6 && k < 8; k++) {
        size_t i = h0 + k;
        if (i >= ht.size()) break;
        float hk = h0 + k;                       // hora (pode passar de 24)
        // evento do sol entre esta hora e a próxima (só depois de "agora")
        float ev = -1; uint8_t kind = 0;
        if (sset > 0 && sset > nowh && sset >= hk && sset < hk + 1) { ev = sset; kind = 1; }
        else if (srise0 > 0 && srise0 > nowh && srise0 >= hk && srise0 < hk + 1) { ev = srise0; kind = 2; }
        else if (srise1 > 0 && srise1 + 24 >= hk && srise1 + 24 < hk + 1) { ev = srise1; kind = 2; }
        WxHour& w = hh[n++];
        if (k == 0) snprintf(w.lb, sizeof(w.lb), "agora"); else snprintf(w.lb, sizeof(w.lb), "%02dh", (int)hk % 24);
        w.t = (int8_t)lroundf(ht[i].as<float>()); w.code = hc[i] | 0; w.pop = (int8_t)(hp[i] | 0); w.kind = 0;
        w.night = (hd[i] | 1) == 0;
        if (k == 0) { w.t = (int8_t)lroundf(wx.temp); w.code = wx.code; }
        if (kind && n < 6 && k > 0) {
          WxHour& e = hh[n++];
          snprintf(e.lb, sizeof(e.lb), "%02d:%02d", (int)ev, (int)lroundf((ev - (int)ev) * 60) % 60);
          e.t = 0; e.code = 0; e.pop = 0; e.kind = kind; e.night = 0;
        }
      }
      // resumo: tarde (até 17h) ou noite (depois)
      char res[64];
      if (now.tm_hour < 17) {
        size_t i15 = 15 < ht.size() ? 15 : 0;
        const char* c = wx_resumo(hc[i15] | 0);
        snprintf(res, sizeof(res), "%s à tarde · máx. %d°", c, (int)lroundf(wx.tmax[0]));
      } else {
        int mn = 99;
        for (size_t i = h0; i < (size_t)(24 + 8) && i < ht.size(); i++) { int v = (int)lroundf(ht[i].as<float>()); if (v < mn) mn = v; }
        size_t i22 = 22 < ht.size() ? 22 : 0;
        snprintf(res, sizeof(res), "%s à noite · mín. %d°", wx_resumo(hc[i22] | 0), mn);
      }
      display_set_wx_hours(hh, n, (int)lroundf(wx.feels), res);
    }
  }
  {                                              // detalhe de cada dia (hoje + 4): curva por hora, vento, sol
    static const char* const DIA_T[] = {"Domingo", "Segunda", "Terça", "Quarta", "Quinta", "Sexta", "Sábado"};
    JsonArray hr2 = d["hourly"]["temperature_2m"].as<JsonArray>();
    for (int i = 0; i < 5 && i < wx.ndays; i++) {
      WxDetail det = {};
      int y = 0, mo = 0, dd2 = 0;
      sscanf((const char*)(days[i] | ""), "%d-%d-%d", &y, &mo, &dd2);
      struct tm t = {};
      t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = dd2; t.tm_hour = 12;
      mktime(&t);
      snprintf(det.dia, sizeof(det.dia), "%s", i == 0 ? "Hoje" : DIA_T[t.tm_wday]);
      snprintf(det.data, sizeof(det.data), "%d de %s", dd2, MESES[t.tm_mon]);
      const char* ds = wmo_text(wx.dcode[i]);
      if (strncmp(ds, "com ", 4) == 0) ds += 4;
      if (strcmp(ds, "céu predominantemente limpo") == 0) ds = "quase limpo";
      if (strcmp(ds, "tempo indefinido") == 0) ds = "";
      snprintf(det.desc, sizeof(det.desc), "%s", ds);
      det.code = wx.dcode[i];
      det.tmax = (int)lroundf(wx.tmax[i]); det.tmin = (int)lroundf(wx.tmin[i]);
      det.pop = wx.pop[i];
      det.wind = (int)lroundf(d["daily"]["wind_speed_10m_max"][i] | 0.0f);
      const char* sr = d["daily"]["sunrise"][i] | "";      // "2026-12-05T05:21" -> "05:21"
      const char* ss = d["daily"]["sunset"][i] | "";
      snprintf(det.nasce, sizeof(det.nasce), "%.5s", strlen(sr) >= 16 ? sr + 11 : "--:--");
      snprintf(det.poe, sizeof(det.poe), "%.5s", strlen(ss) >= 16 ? ss + 11 : "--:--");
      for (int h = 0; h < 24; h++) {
        size_t k = i * 24 + h;
        float v = k < hr2.size() ? hr2[k].as<float>() : wx.tmin[i];
        det.t[h] = (int8_t)lroundf(v);
      }
      display_set_wx_detail(i, det);
    }
  }
  if (LOG_DETALHADO) Serial.printf("[S3] Clima: %.1f °C, %s\n", wx.temp, wmo_text(wx.code));
  return true;
}

// O clima é atualizado por uma tarefa em segundo plano (núcleo 0), para a busca na internet
// nunca travar a escuta da wake word nem atrasar uma resposta. Quem pede o clima usa o que já
// está na memória; só busca na hora se ainda não tiver nenhum dado.
static SemaphoreHandle_t g_wx_mtx = nullptr;
static volatile bool g_ui_busy = false;          // true enquanto atende um comando
static volatile bool g_bg_net = false;           // true enquanto o clima/capa/agenda usam uma conexão segura
bool update_weather(bool force = false) {
  if (!force && wx.ok) return true;              // a tarefa de fundo mantém atualizado
  if (g_wx_mtx && xSemaphoreTake(g_wx_mtx, pdMS_TO_TICKS(12000)) != pdTRUE) return wx.ok;
  bool r = update_weather_impl(force);
  if (g_wx_mtx) xSemaphoreGive(g_wx_mtx);
  return r;
}
static void agenda_tick();                      // cards da Agenda na tela (definida junto da ponte)
static void weather_task(void*) {
  unsigned long last = 0;
  bool first = true;
  uint32_t cov_done = 0;
  unsigned long cov_retry_at = 0;
  for (;;) {
    // 1) capa do álbum da faixa nova (primeiro: é o que aparece na tela)
    if (!g_ui_busy && g_cov_ver != cov_done && millis() - g_cov_changed_at > 250) {   // dados da faixa assentaram
      char a[96], t[96], al[96];
      uint32_t ver;
      portENTER_CRITICAL(&g_cov_mux);
      ver = g_cov_ver;
      memcpy(a, g_cov_artist, 96); memcpy(t, g_cov_title, 96); memcpy(al, g_cov_album, 96);
      portEXIT_CRITICAL(&g_cov_mux);
      if (cover_from_cache(cover_key(a, (String(t) + "|" + al).c_str()))) { cov_done = ver; if (LOG_DETALHADO) Serial.println("[MÚSICA] Capa (já salva)."); }
      else if (WiFi.status() == WL_CONNECTED && millis() >= cov_retry_at) {   // sem Wi-Fi: tenta quando voltar
        cov_done = ver;
        g_bg_net = true;
        if (fetch_cover(a, t, al) < 0) { cov_done = ver - 1; cov_retry_at = millis() + 10000; }
        g_bg_net = false;
      }
    }
    // 1b) duração: se o celular não mandou, busca na internet (uma vez por faixa)
    {
      static uint32_t dur_done = 0;
      if (!g_ui_busy && cov_done == g_cov_ver && dur_done != g_cov_ver && WiFi.status() == WL_CONNECTED && g_mu.title.length()) {
        dur_done = g_cov_ver;
        if (!g_mu.dur && !g_dur_fb) {
          char a[96], t[96];
          portENTER_CRITICAL(&g_cov_mux);
          memcpy(a, g_cov_artist, 96); memcpy(t, g_cov_title, 96);
          portEXIT_CRITICAL(&g_cov_mux);
          g_bg_net = true;
          uint32_t ms = fetch_duration(a, t);
          g_bg_net = false;
          if (dur_done == g_cov_ver) g_dur_fb = ms;    // (a faixa não mudou no meio da busca)
          if (LOG_DETALHADO) Serial.printf("[MÚSICA] Celular não mandou a duração; internet: %s\n", ms ? "achou" : "não achou");
        }
      }
    }
    // 2) clima
    unsigned long every = wx.ok ? WEATHER_CACHE_MS : 60UL * 1000UL;   // sem dados: tenta de novo a cada 1 min
    if (!g_ui_busy && WiFi.status() == WL_CONNECTED && (first || millis() - last > every)) {
      first = false;
      last = millis();
      g_bg_net = true;
      bool wok = update_weather(true);
      g_bg_net = false;
      if (wok) { if (LOG_DETALHADO) Serial.printf("[S3] Clima: %.0f°, %s\n", wx.temp, wmo_text(wx.code)); }
      else Serial.println("[S3] Clima: falha ao atualizar (tento de novo em 1 min).");
    }
    if (!g_ui_busy && !g_wifi_scanning && WiFi.status() == WL_CONNECTED) net_check();   // internet de verdade? (fora do loop da wake word)
    agenda_tick();                               // 3) agenda da tela (a cada 15 min, ao abrir a tela e depois de mudar algo)
    vTaskDelay(pdMS_TO_TICKS(200));              // confere 5x por segundo (capa nova sai rápido)
  }
}

// Previsão dia a dia (para perguntas sobre outros dias, como "dia 16" ou "próxima segunda").
String forecast_list(int max_dias = WX_DAYS) {
  String s = String("Previsão diária para ") + g_city + ": ";
  int nd = wx.ndays < max_dias ? wx.ndays : max_dias;
  for (int i = 0; i < nd; i++) {
    s += String(wx.label[i]) + ", " + wmo_text(wx.dcode[i]) + ", máxima " + (int)lroundf(wx.tmax[i]) + " e mínima " +
         (int)lroundf(wx.tmin[i]) + " graus, chuva " + wx.pop[i] + " por cento";
    s += (i + 1 < nd) ? "; " : ".";
  }
  return s;
}

// Linha de contexto enviada ao Gemini em toda pergunta.
static bool g_ctx_no_wx = false;                 // true: a pergunta já tem a resposta local do clima; não repete hoje/amanhã no contexto
String build_context() {
  String s;
  struct tm t;
  if (get_now(t)) s += "Agora é " + date_phrase(t) + ", " + time_phrase(t) + " (horário de Brasília). ";
  s += String("O usuário está na cidade de ") + g_city + "; ao mencionar o local, diga apenas \"" + g_city + "\", sem estado nem país. ";
  if (wx.ok && !g_ctx_no_wx) {                   // usa o que já tem (não busca no meio da resposta)
    s += String("Tempo agora lá: ") + (int)lroundf(wx.temp) + " graus, " + wmo_text(wx.code) +
         ", máxima de " + (int)lroundf(wx.tmax[0]) + " e mínima de " + (int)lroundf(wx.tmin[0]) +
         ", chance de chuva de " + wx.pop[0] + " por cento. ";
    for (int day = 0; day < 2; day++) {
      s += day == 0 ? "Hoje" : "Amanhã";
      if (day == 1) s += String(": ") + wmo_text(wx.dcode[1]) + ", máxima " + (int)lroundf(wx.tmax[1]) +
                         ", mínima " + (int)lroundf(wx.tmin[1]) + ", chuva " + wx.pop[1] + " por cento";
      s += ". Médias: ";
      for (int pi = 0; pi < 3; pi++) s += String(PERIODOS[pi]) + " " + (int)lroundf(wx.per[day][pi]) + (pi < 2 ? ", " : " graus. ");
    }
    s += "Ao falar do tempo, fale só do dia e do período que o usuário perguntou; não cite outros dias nem o tempo de agora se ele perguntou de outro dia. ";
  }
  return s;
}

// ------------------- RESPOSTAS LOCAIS (SEM NUVEM) --------------------
static bool has(const String& t, const char* w) { return t.indexOf(w) >= 0; }

// Devolve a frase pronta para hora, data e clima local; "" se não for o caso.
String local_answer(String c) {
  c.toLowerCase();
  struct tm t;
  bool time_ok = get_now(t);

  bool q_hora = has(c, "que hora") || has(c, "horas são") || has(c, "hora é") || has(c, "horário") ||
                (has(c, "hora") && has(c, "agora"));   // tolera erros do Whisper ("que hora te chamar agora")
  bool q_data = has(c, "que dia é hoje") || has(c, "que dia é") || has(c, "data de hoje") ||
                has(c, "dia de hoje") || has(c, "que data");
  bool q_clima = has(c, "clima") || has(c, "previsão do tempo") || (has(c, "temperatura") && (has(c, "hoje") || has(c, "agora") || has(c, "fora") || has(c, "amanhã"))) ||
                 has(c, "vai chover") || has(c, "está chovendo") || has(c, "tá chovendo") ||
                 has(c, "como está o tempo") || has(c, "como tá o tempo") || has(c, "previsão para amanhã");
  bool q_temp = has(c, "quantos graus") || has(c, "graus") || has(c, "frio") || has(c, "calor");
  bool q_quando = has(c, "hoje") || has(c, "amanhã") || has(c, "noite") || has(c, "tarde") ||
                  has(c, "manhã") || has(c, "agora") || has(c, "vai fazer") || has(c, "tá fazendo") || has(c, "está fazendo");
  if (q_temp && q_quando) q_clima = true;
  // pergunta sobre outra cidade ("clima em São Paulo") vai para o Gemini com busca
  bool outra_cidade = has(c, " em ") || has(c, " no ") || has(c, " na ");

  // Clima de outros dias (depois de amanhã, dia da semana, "dia 16", próxima semana, hoje e amanhã juntos)
  bool q_tempo = has(c, "clima") || has(c, "tempo") || has(c, "chover") || has(c, "chuva") || has(c, "graus") ||
                 has(c, "temperatura") || has(c, "frio") || has(c, "calor") || has(c, "previsão");
  bool outro_dia = has(c, "segunda") || has(c, "terça") || has(c, "quarta") || has(c, "quinta") || has(c, "sexta") ||
                   has(c, "sábado") || has(c, "domingo") || has(c, "semana") || has(c, "depois de amanhã") ||
                   has(c, "próximos dias") || has(c, "proximos dias") || (has(c, "hoje") && has(c, "amanhã"));
  for (int i = 0; i + 4 < (int)c.length() && !outro_dia; i++)          // "dia 16", "dia 20"
    if (c.substring(i, i + 4) == "dia " && isdigit((uint8_t)c[i + 4])) outro_dia = true;
  if (q_tempo && outro_dia && !outra_cidade && update_weather() && wx.ndays > 0) return forecast_list();

  if (q_hora && time_ok && !outra_cidade) return "Agora são " + time_phrase(t) + ".";
  if (q_data && time_ok) return "Hoje é " + date_phrase(t) + ".";
  if (q_clima && !outra_cidade && update_weather()) {
    int day = has(c, "amanhã") ? 1 : 0;
    // "amanhã" contém "manhã": no dia seguinte, procura um segundo "manhã"
    bool manha = day ? (c.indexOf("manhã", c.indexOf("amanhã") + 7) >= 0) : has(c, "manhã");
    int pi = has(c, "noite") ? 2 : has(c, "tarde") ? 1 : manha ? 0 : -1;
    if (day == 0 && (has(c, "agora") || has(c, "madrugada") || has(c, "neste momento"))) pi = -1;   // usa o valor atual
    if (pi >= 0) {
      static const char* const PREP[] = {"de manhã", "à tarde", "à noite"};
      return String(day ? "Amanhã" : "Hoje") + " " + PREP[pi] + " a temperatura deve ficar por volta de " +
             (int)lroundf(wx.per[day][pi]) + " graus, com " + wx.pop[day] + " por cento de chance de chuva no dia.";
    }
    if (day == 1) {
      return String("Amanhã em ") + g_city + ", " + wmo_text(wx.dcode[1]) +
             ", com máxima de " + (int)lroundf(wx.tmax[1]) + " e mínima de " + (int)lroundf(wx.tmin[1]) +
             " graus, e " + wx.pop[1] + " por cento de chance de chuva.";
    }
    if (has(c, "agora") || has(c, "madrugada") || has(c, "neste momento"))
      return String("Agora em ") + g_city + " faz " + (int)lroundf(wx.temp) + " graus, " + wmo_text(wx.code) +
             ", com sensação térmica de " + (int)lroundf(wx.feels) + " graus.";
    // "quantos graus tá hoje": a resposta começa pela temperatura de AGORA (a mesma da tela); máxima e mínima vêm depois
    return String("Temperatura atual (fale esta primeiro): agora em ") + g_city + " faz " + (int)lroundf(wx.temp) + " graus, " +
           wmo_text(wx.code) + ", com sensação de " + (int)lroundf(wx.feels) + ". Previsão para o resto de hoje: máxima de " +
           (int)lroundf(wx.tmax[0]) + " e mínima de " + (int)lroundf(wx.tmin[0]) + " graus, com " + wx.pop[0] +
           " por cento de chance de chuva.";
  }
  return "";
}

// ------------------------- GEMINI (RESERVA) --------------------------
String ask_gemini(const String& prompt_usuario, bool search = false) {
  if (!ensure_wifi()) return "";

  JsonDocument req(&g_psram_alloc);
  req["systemInstruction"]["parts"][0]["text"] =
      String("Você é ") + ASSISTANT_NAME + ", um assistente de voz de mesa. " + build_context() +
      "Responda em português do Brasil, em no máximo duas frases curtas (até 250 caracteres), de forma direta, "
      "sem markdown, sem emojis, sem listas e sem símbolos especiais. Se não tiver certeza de um fato recente, diga isso.";
  req["contents"][0]["role"] = "user";
  req["contents"][0]["parts"][0]["text"] = prompt_usuario;
  req["generationConfig"]["temperature"] = 0.7;
  req["generationConfig"]["maxOutputTokens"] = search ? 600 : 400;
  if (search) req["tools"][0]["google_search"].to<JsonObject>();   // só quando a pergunta precisa da internet
  String payload;
  serializeJson(req, payload);

  for (int k = 0; k < N_TEXT_MODELS; k++) {
    int m = (preferred_model + k) % N_TEXT_MODELS;
    const char* model = TEXT_MODELS[m];

    WiFiClientSecure client;
    client.setInsecure();
      HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(15000);
    http.setReuse(false);

    String url = String("https://generativelanguage.googleapis.com/v1beta/models/") + model + ":generateContent";
    if (!http.begin(client, url)) { Serial.println("[S3] Gemini: begin falhou"); continue; }
    http.addHeader("Content-Type", "application/json");
    http.addHeader("x-goog-api-key", GEMINI_API_KEY);

    int code = http.POST(payload);
    String resp = (code > 0) ? http.getString() : String(HTTPClient::errorToString(code));
    http.end();

    if (code == 200) {
      JsonDocument res(&g_psram_alloc);
      if (!deserializeJson(res, resp)) {
        String out = "";
        JsonArray parts = res["candidates"][0]["content"]["parts"].as<JsonArray>();
        for (JsonVariant p : parts) out += String((const char*)(p["text"] | ""));
        out.trim();
        if (out.length() > 0) {
          preferred_model = m;
          Serial.printf("[S3] Gemini texto (%s): %s\n", model, out.c_str());
          return out;
        }
      }
    } else {
      Serial.printf("[S3] Gemini texto (%s) HTTP %d: %.160s\n", model, code, resp.c_str());
      if (code == 401 || code == 403) { Serial.println("[S3] Chave Gemini inválida ou sem permissão."); return ""; }
    }
  }
  return "";
}

// Recebe a resposta JSON do TTS e decodifica o campo "data" (base64) direto para o out_buffer.
class TtsSink : public Stream {
 public:
  size_t total = 0, olen = 0;
  int state = 0;                                 // 0 procura "data", 1 espera ':', 2 espera '"', 3 base64, 4 fim
  bool full = false;
  uint32_t rate = 0;
  char head[200];
  void begin() { total = olen = 0; state = 0; full = false; rate = 0; memset(win, 0, sizeof(win)); qn = 0; hn = 0; head[0] = 0; rp = -1; }
  size_t write(uint8_t b) override { put((char)b); return 1; }
  size_t write(const uint8_t* d, size_t n) override { for (size_t i = 0; i < n; i++) put((char)d[i]); return n; }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
 private:
  char win[8] = {0};                             // últimos caracteres (para achar "data" e "rate=")
  uint8_t q[4]; int qn = 0;
  int hn = 0, rp = -1;                           // rp >= 0: lendo os dígitos depois de "rate="
  static int b64(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  }
  void out(uint8_t v) { if (olen < OUT_MAX_BYTES) out_buffer[olen++] = v; else full = true; }
  void put(char c) {
    total++;
    if (hn < (int)sizeof(head) - 1) { head[hn++] = c; head[hn] = 0; }
    if (state == 3) {
      if (c == '"') {                            // fim do base64 (sobras antes do "=")
        if (qn >= 2) out((q[0] << 2) | (q[1] >> 4));
        if (qn >= 3) out((q[1] << 4) | (q[2] >> 2));
        state = 4; return;
      }
      int v = b64(c);
      if (v < 0) return;                         // '=', barra invertida, quebras: ignora
      q[qn++] = (uint8_t)v;
      if (qn == 4) { out((q[0] << 2) | (q[1] >> 4)); out((q[1] << 4) | (q[2] >> 2)); out((q[2] << 6) | q[3]); qn = 0; }
      return;
    }
    if (state == 4) return;
    if (rp >= 0) {                               // "rate=24000"
      if (c >= '0' && c <= '9' && rp < 7) { rate = rate * 10 + (c - '0'); rp++; }
      else { if (rate < 8000 || rate > 48000) rate = 0; rp = -1; }
    }
    memmove(win, win + 1, 7); win[7] = c;
    if (state == 0) {
      if (!memcmp(win + 2, "\"data\"", 6)) state = 1;
      else if (!memcmp(win + 3, "rate=", 5)) { rate = 0; rp = 0; }
    } else if (state == 1) { if (c == ':') state = 2; }
    else if (state == 2) { if (c == '"') { state = 3; qn = 0; } }
  }
};
static TtsSink tts_sink;

// --------------------------- TTS (GEMINI) ----------------------------
// Pede o áudio ao Gemini TTS (JSON com PCM em base64) e decodifica para out_buffer.
bool gemini_synthesize(const String& texto, size_t& pcm_off, size_t& pcm_len, uint32_t& rate) {
  if (!ensure_wifi()) return false;

  JsonDocument d(&g_psram_alloc);
  d["contents"][0]["parts"][0]["text"] = texto;
  d["generationConfig"]["responseModalities"][0] = "AUDIO";
  d["generationConfig"]["speechConfig"]["voiceConfig"]["prebuiltVoiceConfig"]["voiceName"] = GEMINI_TTS_VOICE;
  String body;
  serializeJson(d, body);

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(30000);
  http.setReuse(false);

  String url = String("https://generativelanguage.googleapis.com/v1beta/models/") + GEMINI_TTS_MODEL + ":generateContent";
  if (!http.begin(client, url)) { Serial.println("[S3] Gemini TTS: begin falhou"); return false; }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-goog-api-key", GEMINI_API_KEY);

  int code = http.POST(body);
  Serial.printf("[S3] Gemini TTS HTTP %d\n", code);
  if (code != 200) {
    String resp = (code > 0) ? http.getString() : String(HTTPClient::errorToString(code));
    Serial.printf("[S3] Gemini TTS erro: %.300s\n", resp.c_str());
    http.end();
    return false;
  }

  // Lê a resposta e já decodifica o base64 do áudio direto no out_buffer (sem guardar o JSON inteiro:
  // antes isso exigia um buffer de 2,8 MB na PSRAM).
  tts_sink.begin();
  int r = http.writeToStream(&tts_sink);
  http.end();
  size_t olen = tts_sink.olen;
  Serial.printf("[S3] Resposta do TTS: %u bytes, áudio %u bytes (writeToStream=%d%s)\n", (unsigned)tts_sink.total,
                (unsigned)olen, r, tts_sink.full ? ", ÁUDIO CORTADO no limite" : "");
  if (tts_sink.state < 3) { Serial.printf("[S3] Resposta do TTS sem áudio: %s\n", tts_sink.head); return false; }
  if (olen < 1000) { Serial.println("[S3] Áudio curto demais."); return false; }
  rate = tts_sink.rate ? tts_sink.rate : OUT_RATE;
  pcm_off = 0;
  pcm_len = olen & ~(size_t)1;
  if (LOG_DETALHADO) Serial.printf("[S3] Áudio: %.2f s a %u Hz\n", (float)(pcm_len / 2) / (float)rate, (unsigned)rate);
  return true;
}

// ------------------------ ENVIO PARA O WROOM -------------------------
bool send_audio_to_wroom(const uint8_t* data, size_t n, uint32_t rate) {
  n &= ~(size_t)1;
  link_drain();
  Serial1.printf("AUDIO:%u:%u\n", (unsigned)n, (unsigned)rate);

  size_t sent = 0;
  int inflight = 0;
  unsigned long last = millis();

  while (sent < n) {
    while (Serial1.available()) {
      char c = (char)Serial1.read();
      if (c == 'A') { if (inflight > 0) inflight--; last = millis(); }
      else if (c == 'E') { Serial.println("[S3] WROOM reportou erro durante o envio."); return false; }
    }
    if (inflight < WINDOW) {
      size_t c = n - sent;
      if (c > CHUNK_BYTES) c = CHUNK_BYTES;
      Serial1.write(data + sent, c);
      sent += c;
      inflight++;
      last = millis();
    } else {
      if (millis() - last > 3000) { Serial.println("[S3] Timeout aguardando ACK do WROOM."); return false; }
      delay(1);
    }
  }

  uint32_t play_ms = (uint32_t)(((uint64_t)(n / 2) * 1000) / rate);
  char r = link_wait_done(play_ms + 4000);
  if (r != 'D') { Serial.printf("[S3] WROOM não confirmou o fim da reprodução (resp=%d)\n", (int)r); return false; }
  return true;
}

// ------------------- STREAMING PARA O WROOM --------------------------
// Protocolo: "STREAM:<rate>\n", depois blocos [len16 LE][PCM], e len=0 no fim.
// O WROOM toca cada bloco assim que chega; o S3 guarda a fila na PSRAM.
#define STREAM_PREBUFFER_BYTES ((size_t)OUT_RATE * 2 * 200 / 1000)   // 0,2 s de áudio e já começa a tocar
#define STREAM_WINDOW_BYTES    ((size_t)WINDOW * CHUNK_BYTES)

struct Streamer {
  bool active = false, failed = false;
  size_t sent = 0, acked = 0, avail = 0;
  uint32_t rate = OUT_RATE;
  unsigned long last = 0;
  const uint8_t* buf = nullptr;
};
static Streamer stx;
static unsigned long g_first_audio_ms = 0;      // instante em que a voz começou a tocar

static void stream_poll_acks() {
  while (Serial1.available()) {
    char c = (char)Serial1.read();
    if (c == 'A') { stx.acked += CHUNK_BYTES; stx.last = millis(); }
    else if (c == 'E') {
      if (!stx.failed) Serial.println("[S3] WROOM reportou erro no streaming.");
      stx.failed = true;
    }
  }
}

// Envia o que já chegou, sem bloquear (respeita a janela de controle de fluxo).
void stream_pump() {
  if (!stx.active || stx.failed) return;
  stream_poll_acks();
  while (!stx.failed) {
    size_t pending = (stx.avail - stx.sent) & ~(size_t)1;
    size_t inflight = (stx.sent > stx.acked) ? stx.sent - stx.acked : 0;
    if (pending == 0 || inflight >= STREAM_WINDOW_BYTES) break;
    size_t c = pending;
    if (c > CHUNK_BYTES) c = CHUNK_BYTES;
    if (c > STREAM_WINDOW_BYTES - inflight) c = (STREAM_WINDOW_BYTES - inflight) & ~(size_t)1;
    if (c == 0) break;
    {                                            // volume deste pedaço da fala -> ondas da tela
      const int16_t* smp = (const int16_t*)(stx.buf + stx.sent);
      size_t ns = c / 2; float acc = 0; size_t k = 0;
      for (size_t i = 0; i < ns; i += 4, k++) { float v = smp[i]; acc += v * v; }
      if (k) display_set_level(sqrtf(acc / k) / 3500.0f);
    }
    uint8_t h[2] = {(uint8_t)(c & 0xFF), (uint8_t)(c >> 8)};
    Serial1.write(h, 2);
    Serial1.write(stx.buf + stx.sent, c);
    stx.sent += c;
    stx.last = millis();
  }
}

void stream_begin(const uint8_t* buf, uint32_t rate) {
  link_drain();
  Serial1.printf("STREAM:%u\n", (unsigned)rate);
  stx = Streamer();
  stx.active = true;
  stx.buf = buf;
  stx.rate = rate;
  stx.last = millis();
  g_first_audio_ms = millis();
  display_set_state(UI_SPEAK);
}

// Envia o restante, marca o fim e espera o WROOM terminar de tocar.
bool stream_finish() {
  if (!stx.active) return false;
  while (!stx.failed && ((stx.avail & ~(size_t)1) > stx.sent)) {
    stream_pump();
    if (millis() - stx.last > 3000) { Serial.println("[S3] Timeout aguardando ACK do WROOM."); stx.failed = true; break; }
    delay(1);
  }
  uint8_t z[2] = {0, 0};
  Serial1.write(z, 2);
  size_t left = (stx.sent > stx.acked) ? stx.sent - stx.acked : 0;
  uint32_t ms = (uint32_t)(((uint64_t)(left / 2) * 1000) / stx.rate) + 4000;
  char r = link_wait_done(ms);
  stx.active = false;
  if (r != 'D') Serial.printf("[S3] WROOM não confirmou o fim do streaming (resp=%d)\n", (int)r);
  return r == 'D' && !stx.failed;
}

static void (*ws_idle_hook)() = nullptr;        // chamado enquanto o WebSocket espera dados

// ---------------------- WEBSOCKET (TLS) MÍNIMO -----------------------
// Cliente próprio: as bibliotecas comuns limitam o tamanho da mensagem,
// e o Live envia mensagens grandes com áudio em base64.
class MiniWS {
 public:
  WiFiClientSecure c;
  bool use_hook = true;                          // false = conexão aberta em segundo plano (não mexe no áudio)
  uint16_t close_code = 0;
  String close_reason;

  bool connect(const char* host, const String& path) {
    close_code = 0;
    close_reason = "";
    c.setInsecure();
    c.setHandshakeTimeout(6);                    // handshake: desiste rápido e tenta de novo
    if (!c.connect(host, 443)) { Serial.println("[Live] Falha na conexão TLS."); return false; }
    c.setTimeout(6);                             // só depois de conectar (antes dava "setSocketOption(): fail on 0")

    uint8_t rnd[16];
    for (int i = 0; i < 16; i += 4) { uint32_t r = esp_random(); memcpy(rnd + i, &r, 4); }
    unsigned char key[32];
    size_t klen = 0;
    mbedtls_base64_encode(key, sizeof(key), &klen, rnd, 16);
    key[klen] = 0;

    c.print(String("GET ") + path + " HTTP/1.1\r\n" +
            "Host: " + host + "\r\n" +
            "Upgrade: websocket\r\nConnection: Upgrade\r\n" +
            "Sec-WebSocket-Key: " + (const char*)key + "\r\n" +
            "Sec-WebSocket-Version: 13\r\n\r\n");

    String status = c.readStringUntil('\n');
    bool ok = status.indexOf(" 101") > 0;
    String hdrs;
    for (;;) {                                   // consome os cabeçalhos
      String l = c.readStringUntil('\n');
      if (l.length() <= 1) break;
      if (!ok) hdrs += l;
    }
    if (!ok) {
      String body;
      unsigned long t0 = millis();
      while (millis() - t0 < 1500 && body.length() < 400) {
        while (c.available() && body.length() < 400) body += (char)c.read();
        delay(5);
      }
      Serial.printf("[Live] Handshake recusado: %s | %s\n", status.c_str(), body.c_str());
      c.stop();
    }
    return ok;
  }

  bool send_frame(uint8_t op, const uint8_t* data, size_t n) {
    uint8_t h[14];
    size_t hl = 0;
    h[hl++] = 0x80 | op;
    if (n < 126) { h[hl++] = 0x80 | (uint8_t)n; }
    else if (n < 65536) { h[hl++] = 0x80 | 126; h[hl++] = n >> 8; h[hl++] = n & 0xFF; }
    else { h[hl++] = 0x80 | 127; for (int i = 7; i >= 0; i--) h[hl++] = (i >= 4) ? 0 : (uint8_t)((uint64_t)n >> (8 * i)); }
    uint32_t r = esp_random();
    uint8_t mk[4];
    memcpy(mk, &r, 4);
    memcpy(h + hl, mk, 4);
    hl += 4;
    if (c.write(h, hl) != hl) return false;
    uint8_t tmp[512];
    size_t off = 0;
    while (off < n) {
      size_t k = n - off;
      if (k > sizeof(tmp)) k = sizeof(tmp);
      for (size_t i = 0; i < k; i++) tmp[i] = data[off + i] ^ mk[(off + i) & 3];
      if (c.write(tmp, k) != k) return false;
      off += k;
    }
    return true;
  }

  bool send_text(const String& s) { return send_frame(0x1, (const uint8_t*)s.c_str(), s.length()); }

  void close() {
    uint8_t cb[2] = {0x03, 0xE8};                // 1000 = encerramento normal
    send_frame(0x8, cb, 2);
    delay(20);
    c.stop();
  }

  // Lê uma mensagem completa (junta fragmentos). Retorna o opcode (1 texto, 2 binário),
  // 8 se o servidor fechou, -1 em timeout/erro.
  int read_message(uint8_t* buf, size_t cap, size_t& len, bool& overflow, uint32_t to) {
    len = 0;
    overflow = false;
    int msg_op = -1;
    for (;;) {
      uint8_t h[2];
      if (!read_exact(h, 2, to)) return -1;
      bool fin = h[0] & 0x80;
      uint8_t op = h[0] & 0x0F;
      bool masked = h[1] & 0x80;
      uint64_t pl = h[1] & 0x7F;
      if (pl == 126) {
        uint8_t e[2];
        if (!read_exact(e, 2, to)) return -1;
        pl = ((uint64_t)e[0] << 8) | e[1];
      } else if (pl == 127) {
        uint8_t e[8];
        if (!read_exact(e, 8, to)) return -1;
        pl = 0;
        for (int i = 0; i < 8; i++) pl = (pl << 8) | e[i];
      }
      uint8_t mk[4] = {0, 0, 0, 0};
      if (masked && !read_exact(mk, 4, to)) return -1;

      if (op >= 0x8) {                           // quadros de controle
        uint8_t cb[128];
        size_t n = (pl > 125) ? 125 : (size_t)pl;
        if (!read_exact(cb, n, to)) return -1;
        if (masked) for (size_t i = 0; i < n; i++) cb[i] ^= mk[i & 3];
        if (op == 0x9) { send_frame(0xA, cb, n); continue; }   // ping -> pong
        if (op == 0x8) {
          close_code = (n >= 2) ? (uint16_t)((cb[0] << 8) | cb[1]) : 0;
          cb[n] = 0;
          close_reason = (n > 2) ? String((const char*)cb + 2) : String("");
          return 8;
        }
        continue;                                // pong
      }

      if (op != 0) msg_op = op;
      size_t start = len;
      uint64_t left = pl;
      while (left > 0) {
        size_t room = cap - len;
        if (room == 0) {                         // não cabe: descarta o resto
          overflow = true;
          uint8_t tmp[256];
          size_t k = (left > sizeof(tmp)) ? sizeof(tmp) : (size_t)left;
          if (!read_exact(tmp, k, to)) return -1;
          left -= k;
          continue;
        }
        size_t k = (left < room) ? (size_t)left : room;
        if (!read_exact(buf + len, k, to)) return -1;
        if (masked) for (size_t i = 0; i < k; i++) buf[len + i] ^= mk[(len - start + i) & 3];
        len += k;
        left -= k;
      }
      if (fin) return msg_op;
    }
  }

 private:
  bool read_exact(uint8_t* d, size_t n, uint32_t to) {
    size_t got = 0;
    unsigned long t0 = millis();
    unsigned long last_hook = millis();
    while (got < n) {
      if (use_hook && ws_idle_hook && millis() - last_hook >= 5) { ws_idle_hook(); last_hook = millis(); }   // mesmo lendo, o WROOM não pode ficar sem áudio
      int a = c.available();
      if (a > 0) {
        int r = c.read(d + got, n - got);
        if (r > 0) { got += r; t0 = millis(); continue; }
      }
      if (!c.connected() && c.available() <= 0) return false;
      if (millis() - t0 > to) return false;
      if (use_hook && ws_idle_hook) ws_idle_hook();   // alimenta o WROOM enquanto espera
      delay(1);
    }
    return true;
  }
};

// --------------------------- GEMINI LIVE -----------------------------
// Extrai o texto de um campo JSON "chave": "..." a partir de p (sem desescapar tudo).
static String json_string_after(const char* p, const char* key) {
  const char* k = strstr(p, key);
  if (!k) return "";
  const char* q = strchr(k + strlen(key), ':');
  if (!q) return "";
  q = strchr(q, '"');
  if (!q) return "";
  q++;
  String s;
  while (*q && *q != '"') {
    if (*q == '\\' && q[1]) {
      q++;
      if (*q == 'n') s += ' ';
      else if (*q != 'u') s += *q;
      else { q += 4; s += '?'; }               // \uXXXX raro em pt-BR; ignora
    } else {
      s += *q;
    }
    q++;
  }
  return s;
}

struct LiveResult {
  size_t pcm_len = 0;
  uint32_t rate = OUT_RATE;
  bool turn_complete = false;
  bool used_search = false;
  bool thinking = false;
  bool server_cut = false;                       // servidor fechou no meio da fala (ex.: 1011)
  String heard;                                  // o que o Gemini entendeu da voz do usuário (modo áudio)
  bool truncated = false;
  const char* end_reason = "?";
  bool streamed = false;                         // já começou a tocar no WROOM
  bool ruido = false;                            // o Gemini só ouviu ruído: a resposta ("Não entendi") não toca
  String said;                                   // transcrição do que a voz falou
  bool tool_pending = false;                     // a IA chamou uma função (ex.: controlar_musica)
  bool tool_ran = false;                         // já executou uma função da agenda/e-mail nesta resposta
  bool wx_checked = false;                       // já conferiu se a pergunta é sobre o tempo
  String tool_id, tool_name, tool_acao;
  String tool_args;                              // argumentos da função em JSON (agenda/e-mail)
};

// Processa uma mensagem do servidor (JSON terminado em '\0').
static void live_process(const char* js, LiveResult& r) {
  if (strstr(js, "\"toolCall\"") && !strstr(js, "\"inlineData\"")) {   // função chamada pela IA
    JsonDocument d(&g_psram_alloc);
    if (!deserializeJson(d, js)) {
      JsonObject fc = d["toolCall"]["functionCalls"][0];
      if (!fc.isNull()) {
        r.tool_id = (const char*)(fc["id"] | "");
        r.tool_name = (const char*)(fc["name"] | "");
        r.tool_acao = (const char*)(fc["args"]["acao"] | "");
        if (!r.tool_acao.length()) r.tool_acao = (const char*)(fc["args"]["pergunta"] | "");
        r.tool_args = ""; serializeJson(fc["args"], r.tool_args);
        r.tool_pending = true;
      }
    }
    return;
  }
  const char* p = js;
  while ((p = strstr(p, "\"inlineData\"")) != nullptr) {
    const char* rp = strstr(p, "rate=");
    const char* k = strstr(p, "\"data\"");
    if (!k) break;
    if (rp && rp < k) {
      long v = atol(rp + 5);
      if (v >= 8000 && v <= 48000) r.rate = (uint32_t)v;
    }
    const char* q = strchr(k + 6, ':');
    q = q ? strchr(q, '"') : nullptr;
    const char* e = q ? strchr(q + 1, '"') : nullptr;
    if (!e) break;
    q++;
    if (!r.truncated) {
      size_t olen = 0;
      int rc = mbedtls_base64_decode(out_buffer + r.pcm_len, OUT_MAX_BYTES - r.pcm_len, &olen,
                                     (const unsigned char*)q, (size_t)(e - q));
      if (rc == 0) r.pcm_len += olen;
      else r.truncated = true;                   // passou de OUT_MAX_SECONDS
    }
    p = e + 1;
  }
  const char* ot = strstr(js, "\"outputTranscription\"");
  if (ot) r.said += json_string_after(ot, "\"text\"");
  const char* it = strstr(js, "\"inputTranscription\"");
  if (it) r.heard += json_string_after(it, "\"text\"");
  if (strstr(js, "\"groundingMetadata\"")) r.used_search = true;
  if (strstr(js, "\"thought\"") || strstr(js, "\"text\": \"**")) r.thinking = true;   // modelo raciocinando (ainda sem áudio)
  if (strstr(js, "\"turnComplete\"")) { r.turn_complete = true; r.end_reason = "turnComplete"; }
  if (strstr(js, "\"generationComplete\"")) { r.turn_complete = true; r.end_reason = "generationComplete"; }   // todo o áudio já foi enviado
}

static String g_bot_prev;                        // última fala do Voyager nesta conversa (para validar o "sim")
static String g_tool_heard;                      // o que o usuário disse no turno em que a IA chamou a função
static String g_tool_res_turno;                  // resultado da agenda/e-mail neste comando (se a voz falhar, é falado)
static volatile bool g_ag_force = false;         // pede para buscar a agenda da tela de novo
#ifndef AGENDA_URL
static void agenda_tick() {}
#endif
#ifdef AGENDA_URL
// ---------- Ponte Google Agenda / Gmail / Tarefas (Apps Script na conta do usuário; endereço com a chave em agenda_secret.h) ----------
static String ponte_get(const String& q, size_t maxlen = 1500, bool fundo = false) {
  String url = String(AGENDA_URL) + (strchr(AGENDA_URL, '?') ? "&" : "?") + q;
  uint32_t t0 = millis();
  WiFiClientSecure c; c.setInsecure();
  HTTPClient h;
  h.setConnectTimeout(fundo ? 6000 : 7000); h.setTimeout(fundo ? 12000 : 10000);   // fundo (lista da tela): desiste antes
  h.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);   // o Apps Script responde por um redirecionamento
  if (!h.begin(c, url)) return "ERRO: não consegui falar com a agenda.";
  int code = h.GET();
  // Erro passageiro do Google (HTTP 500/503) ou conexão que caiu: tenta mais 1 vez. E-mail não (poderia ir duas vezes).
  bool pode_repetir = !q.startsWith("acao=enviar") && !q.startsWith("acao=responder");
  if ((code >= 500 || code == -1) && pode_repetir) {
    Serial.printf("[AGENDA] HTTP %d; tentando de novo...\n", code);
    h.end(); c.stop();
    delay(800);
    if (h.begin(c, url)) code = h.GET();
  }
  String b = code == 200 ? h.getString() : String("ERRO: a agenda respondeu HTTP ") + code + ".";
  h.end();
  b.trim();
  if (b.length() > maxlen) b = b.substring(0, maxlen) + "...";
  if (!fundo || LOG_DETALHADO) Serial.printf("[AGENDA] %s em %u ms (HTTP %d): %.90s\n", q.substring(0, q.indexOf('&') > 0 ? q.indexOf('&') : q.length()).c_str(),
                (unsigned)(millis() - t0), code, b.c_str());
  return b;
}
static String pa(JsonDocument& a, const char* k) { return url_encode(a[k] | ""); }
// Ações que mudam algo (criar, apagar, editar, enviar, responder): sem confirmado=true o script só mostra o que faria (previa).
// E o mesmo pedido repetido em até 2 min não é refeito (a IA às vezes chama a função 2 vezes).
static String ponte_acao(const String& name, const String& args, const String& q, bool confirmado, const char* ok_prefix) {
  static String ult_args[2], ult_res[2]; static uint32_t ult_t[2] = {0, 0};
  if (!confirmado) return ponte_get(q + "&previa=1") + " (Ainda NÃO foi feito: confirme com o usuário e chame de novo com confirmado=true.)";
  String key = name + args;
  for (int i = 0; i < 2; i++)
    if (key == ult_args[i] && millis() - ult_t[i] < 120000) {
      Serial.printf("[AGENDA] %s repetido: ignorado (já foi feito).\n", name.c_str());
      return ult_res[i] + " (Já foi feito; não chame de novo.)";
    }
  String rr = ponte_get(q);
  if (q.startsWith("acao=criar") || q.startsWith("acao=excluir") || q.startsWith("acao=editar")) g_ag_force = true;   // tela da Agenda: busca de novo
  if (rr.startsWith(ok_prefix) || rr.startsWith("Já existia")) {
    int k = millis() - ult_t[0] > millis() - ult_t[1] ? 0 : 1;   // troca o mais antigo
    ult_args[k] = key; ult_res[k] = rr; ult_t[k] = millis();
  }
  return rr;
}
// ---------- Agenda na TELA (cards por categoria, rolagem até o fim do mês) ----------
struct AgEv { int16_t y; int8_t mo, d; int16_t ini, fim; bool allday, meet; uint8_t cat; char tit[48]; };
#define AG_MAX 60
static AgEv* g_ag = nullptr;                     // na PSRAM (alocada na 1ª busca)
static int g_ag_n = 0;
static bool g_ag_ok = false;                     // já chegou alguma lista
// Só caracteres que as fontes da tela têm (ASCII + Latin-1): tira emoji e afins.
static void ag_clean(const char* in, char* out, size_t sz) {
  size_t o = 0;
  const uint8_t* p = (const uint8_t*)in;
  while (*p && o + 3 < sz) {
    if (*p < 0x80) { if (!(*p == ' ' && o > 0 && out[o - 1] == ' ')) out[o++] = *p; p++; continue; }   // sem espaço duplo
    int len = (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 1;
    uint32_t cp = len == 2 ? ((p[0] & 0x1F) << 6) | (p[1] & 0x3F) : 0;
    if (len == 2 && cp >= 0xA0 && cp <= 0xFF) { out[o++] = p[0]; out[o++] = p[1]; }
    else if (len == 3 && p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0x93 || p[2] == 0x94)) out[o++] = '-';   // travessão -> hífen
    else if (len == 3 && p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0x98 || p[2] == 0x99)) out[o++] = '\'';  // aspas curvas
    for (int i = 0; i < len && *p; i++) p++;
  }
  while (o > 0 && out[o - 1] == ' ') o--;
  out[o] = 0;
}
// minúsculas e sem acento (para achar a categoria pelas palavras do título)
static String ag_norm(const char* t) {
  static const char* const DE[] = {"á","à","â","ã","é","ê","í","ó","ô","õ","ú","ç","Á","À","Â","Ã","É","Ê","Í","Ó","Ô","Õ","Ú","Ç"};
  static const char PARA[] = "aaaaeeiooouc" "aaaaeeiooouc";
  String s = String(" ") + t + " ";
  for (int i = 0; i < 24; i++) s.replace(DE[i], String(PARA[i]));
  s.toLowerCase();
  return s;
}
// 0 outros, 1 estudo, 2 esporte, 3 saúde, 4 reunião, 5 festa
static uint8_t ag_cat(const char* tit, bool meet) {
  String s = ag_norm(tit);
  auto tem = [&](std::initializer_list<const char*> ws) { for (const char* w : ws) if (s.indexOf(w) >= 0) return true; return false; };
  if (tem({"dentista", "medic", "consulta", "exame de", "exames", "fisio", "psicolog", "terapia", "vacina", "hospital", "clinica", "ortodont", "oftalmo", "nutri"})) return 3;
  if (tem({"prova", "estud", "aula", "tcc", "faculdade", "fsg", "curso", "trabalho de", "seminario", "apresentacao", "entrega", "revisao", "estagio", "avaliacao"})) return 1;
  if (tem({"futebol", "futsal", "academia", "treino", "jogo", "corrida", "natacao", "volei", "basquete", "bike", "pedal", "crossfit", "caminhada", "luta", "jiu"})) return 2;
  if (tem({"reuniao", " call", "meet", "entrevista", "meeting", "alinhamento", "daily"}) || meet) return 4;
  if (tem({"aniver", "niver", "festa", "churras", "jantar", "almoco", "formatura", "casamento", "role "})) return 5;
  return 0;
}
static const char* const AG_CAT_NOME[] = {"Compromisso", "Estudo", "Esporte", "Saúde", "Reunião", "Festa"};
static const char* const AG_SEM[] = {"dom", "seg", "ter", "qua", "qui", "sex", "sáb"};
static int ag_daynum(int y, int mo, int d) { struct tm t = {}; t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = 12; return (int)(mktime(&t) / 86400); }
// Monta os cards (rótulo do dia, linha de baixo) e o "próximo compromisso" da tela inicial.
static void agenda_publish() {
  struct tm now;
  if (!get_now(now)) return;
  int hoje = ag_daynum(now.tm_year + 1900, now.tm_mon + 1, now.tm_mday), agora = now.tm_hour * 60 + now.tm_min;
  static AgItem* it = nullptr;                   // ~7 KB na PSRAM
  if (!it) it = (AgItem*)ps_calloc(AG_MAX, sizeof(AgItem));
  if (!it || !g_ag) return;
  int n = 0, prox = -1;
  for (int i = 0; i < g_ag_n; i++) {
    const AgEv& e = g_ag[i];
    int dn = ag_daynum(e.y, e.mo, e.d), dd = dn - hoje;
    if (dd < 0 || (dd == 0 && !e.allday && e.fim <= agora && e.fim > e.ini)) continue;   // já passou
    AgItem& a = it[n++];
    if (dd == 0) snprintf(a.dia, sizeof(a.dia), "Hoje");
    else if (dd == 1) snprintf(a.dia, sizeof(a.dia), "Amanhã");
    else { struct tm t = {}; t.tm_year = e.y - 1900; t.tm_mon = e.mo - 1; t.tm_mday = e.d; t.tm_hour = 12; mktime(&t);
           snprintf(a.dia, sizeof(a.dia), "%s %02d/%02d", AG_SEM[t.tm_wday], e.d, e.mo); }
    char hr[24];
    if (e.allday) snprintf(hr, sizeof(hr), "dia todo");
    else snprintf(hr, sizeof(hr), "%02d:%02d - %02d:%02d", e.ini / 60, e.ini % 60, e.fim / 60, e.fim % 60);
    snprintf(a.sub, sizeof(a.sub), "%s · %s%s", AG_CAT_NOME[e.cat], hr, e.meet ? " · Meet" : "");
    snprintf(a.tit, sizeof(a.tit), "%s", e.tit);
    a.cat = e.cat; a.hoje = dd == 0;
    if (prox < 0) {                              // próximo: o primeiro que ainda não acabou (dia todo só se for hoje)
      prox = n - 1;
      char q[32];
      int falta = e.ini - agora;
      if (e.allday) snprintf(q, sizeof(q), "%s", dd == 0 ? "hoje" : dd == 1 ? "amanhã" : a.dia);
      else if (dd == 0 && falta <= 0) snprintf(q, sizeof(q), "agora");
      else if (dd == 0 && falta < 60) snprintf(q, sizeof(q), "em %d min", falta);
      else if (dd == 0) snprintf(q, sizeof(q), "hoje %02d:%02d", e.ini / 60, e.ini % 60);
      else if (dd == 1) snprintf(q, sizeof(q), "amanhã %02d:%02d", e.ini / 60, e.ini % 60);
      else snprintf(q, sizeof(q), "%s %02d:%02d", a.dia, e.ini / 60, e.ini % 60);
      display_set_agenda_next(q, e.tit, e.cat);
    }
  }
  if (prox < 0) display_set_agenda_next("", "", 0);
  display_set_agenda(it, n, g_ag_ok ? 1 : 0);
}
static bool agenda_sync() {
  String r = ponte_get("acao=lista", 8000, true);
  if (!r.startsWith("LISTA")) {
    Serial.printf("[AGENDA] lista para a tela falhou: %.80s\n", r.c_str());
    if (!g_ag_ok) display_set_agenda(nullptr, 0, r.indexOf("desconhecida") >= 0 ? 3 : 2);   // 3 = script antigo, 2 = erro
    return false;
  }
  if (!g_ag) g_ag = (AgEv*)ps_calloc(AG_MAX, sizeof(AgEv));
  if (!g_ag) return false;
  int n = 0, p = r.indexOf('\n');
  while (p >= 0 && n < AG_MAX) {
    int q = r.indexOf('\n', p + 1);
    String ln = r.substring(p + 1, q < 0 ? r.length() : q);
    p = q;
    int y, mo, d, ad, mt, pos = 0, ih, im, fh, fm;   // AAAAMMDD|HHMM|HHMM|diaTodo|meet|título
    if (sscanf(ln.c_str(), "%4d%2d%2d|%2d%2d|%2d%2d|%d|%d|%n", &y, &mo, &d, &ih, &im, &fh, &fm, &ad, &mt, &pos) < 9 || pos <= 0) continue;
    AgEv& e = g_ag[n++];
    e.y = y; e.mo = mo; e.d = d; e.ini = ih * 60 + im; e.fim = fh * 60 + fm; e.allday = ad != 0; e.meet = mt != 0;
    ag_clean(ln.c_str() + pos, e.tit, sizeof(e.tit));
    if (!e.tit[0]) snprintf(e.tit, sizeof(e.tit), "(sem título)");
    e.cat = ag_cat(e.tit, e.meet);
  }
  g_ag_n = n; g_ag_ok = true;
  if (LOG_DETALHADO) Serial.printf("[AGENDA] tela: %d compromisso(s) até o fim do mês\n", n);
  agenda_publish();
  return true;
}
static void agenda_tick() {
  static unsigned long last = 0, last_pub = 0, retry_at = 0;
  bool want = display_take_agenda_req();
  if (want) g_ag_force = true;
  bool due = !g_ag_ok ? millis() > 40000 && millis() >= retry_at : millis() - last > 15UL * 60UL * 1000UL;
  // Só com folga de RAM interna (cada conexão segura gasta ~40 KB): nunca junto com uma conversa em andamento
  bool ram_ok = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) > 90 * 1024 && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) > 45 * 1024;
  bool quieto = g_ag_force || g_talk_at == 0 || millis() - g_talk_at > 30000;   // sincronia de rotina só 30 s após a última conversa
  if ((g_ag_force || (due && quieto)) && !g_ui_busy && ram_ok && WiFi.status() == WL_CONNECTED) {
    g_ag_force = false; last = millis(); last_pub = millis();
    g_bg_net = true;
    bool aok = agenda_sync();
    g_bg_net = false;
    if (!aok) retry_at = millis() + 120000;   // falhou: tenta de novo em 2 min
    return;
  }
  if (g_ag_ok && millis() - last_pub > 30000) { last_pub = millis(); agenda_publish(); }   // "em 25 min", "Hoje" -> some o que passou
}
// "8 horas" para hoje quando já são 10h: quer dizer 20:00 (a IA às vezes manda 08:00).
static void hora_pm(JsonDocument& a, const char* kdata, const char* khora) {
  const char* h = a[khora] | "";
  int hh, mm;
  if (sscanf(h, "%d:%d", &hh, &mm) != 2 || hh < 1 || hh > 11) return;
  struct tm t;
  if (!get_now(t)) return;
  char hoje[12]; strftime(hoje, sizeof(hoje), "%Y-%m-%d", &t);
  String d = a[kdata] | "";
  if (d.length() && d != hoje) return;
  if (hh * 60 + mm > t.tm_hour * 60 + t.tm_min) return;   // ainda vai acontecer hoje: deixa
  char nh[8]; snprintf(nh, sizeof(nh), "%02d:%02d", hh + 12, mm);
  Serial.printf("[AGENDA] %s %s já passou hoje: uso %s\n", khora, h, nh);
  a[khora] = String(nh);
}
static String ponte_tool(const String& name, const String& args) {
  JsonDocument a;
  deserializeJson(a, args);
  {                                              // "Marca dentista amanhã às 15h" é criar, não editar (ela chamou editar)
    String uh = String(" ") + g_tool_heard + " "; uh.toLowerCase();
    bool criar = uh.indexOf(" marc") >= 0 || uh.indexOf(" agend") >= 0 || uh.indexOf(" cria") >= 0 ||
                 uh.indexOf(" adiciona") >= 0 || uh.indexOf(" coloca") >= 0 || uh.indexOf(" anota") >= 0 || uh.indexOf(" bota") >= 0;
    bool mudar = uh.indexOf("remarc") >= 0 || uh.indexOf(" muda") >= 0 || uh.indexOf(" mude") >= 0 || uh.indexOf(" alter") >= 0 ||
                 uh.indexOf(" troca") >= 0 || uh.indexOf(" passa") >= 0 || uh.indexOf(" edit") >= 0 || uh.indexOf(" adia") >= 0 ||
                 uh.indexOf(" mov") >= 0 || uh.indexOf(" apaga") >= 0 || uh.indexOf(" exclu") >= 0 || uh.indexOf(" cancel") >= 0;
    if ((name == "agenda_editar" || name == "agenda_excluir") && criar && !mudar) {
      Serial.printf("[AGENDA] %s, mas o usuário pediu para criar (\"%s\"): mando chamar agenda_criar.\n", name.c_str(), g_tool_heard.c_str());
      return "ERRO: o usuário pediu para CRIAR um compromisso novo, não alterar. Chame agenda_criar com o título, a data e a hora "
             "que ele falou (confirmado=false) e pergunte se confirma. Não diga que não encontrou.";
    }
  }
  if (name == "agenda_criar") hora_pm(a, "data", "hora");
  if (name == "agenda_editar") hora_pm(a, a["nova_data"].is<const char*>() && strlen(a["nova_data"] | "") ? "nova_data" : "data", "nova_hora");
  bool conf = a["confirmado"] | false;
  // Ações que mudam algo: SEMPRE passam pela confirmação. A IA às vezes chama direto com confirmado=true;
  // aqui só vale o "confirmado" se nos últimos 3 min ela já mostrou a prévia dessa mesma ação ao usuário.
  static String pend_nome; static uint32_t pend_t = 0;
  bool muda = name == "agenda_criar" || name == "agenda_excluir" || name == "agenda_editar" ||
              name == "email_enviar" || name == "email_responder" || name == "tarefa_criar" || name == "tarefa_concluir";
  if (muda) {
    // Também vale: ela PERGUNTOU "confirma?" no turno anterior e o usuário respondeu que sim agora.
    String bp = g_bot_prev; bp.toLowerCase();
    String uh = String(" ") + g_tool_heard + " "; uh.toLowerCase();
    bool sim = false;
    // (com música tocando a transcrição às vezes sai em outra língua: "Sí", "Oui", "Yes")
    for (const char* w : {"sim", "confirm", "pode", "isso", "claro", " ok", "beleza", "manda", "certo", "fechado", "sí", "uhum", "positivo",
                          " oui", " yes", " si "})
      if (uh.indexOf(w) >= 0) { sim = true; break; }
    if (uh.indexOf("não") >= 0 || uh.indexOf("nao ") >= 0 || uh.indexOf("espera") >= 0 || uh.indexOf(" no ") >= 0 ||
        uh.indexOf(" no.") >= 0 || uh.indexOf(" non") >= 0) sim = false;
    // Só no criar vale a pergunta falada: editar/apagar/e-mail PRECISAM da prévia do script, que traz o nome real
    // do compromisso ("Prova de Programação Modelagem Web"), não o que o usuário falou ("programação modal web").
    bool perguntou = (name == "agenda_criar" || name == "tarefa_criar" || name == "tarefa_concluir") && bp.indexOf("confirma") >= 0;
    if (conf && !(pend_nome == name && millis() - pend_t < 180000) && !(perguntou && sim)) {
      Serial.printf("[AGENDA] %s veio com confirmado=true sem pedir antes: vira prévia.\n", name.c_str());
      conf = false;
    }
    // Mesmo com a prévia feita, o usuário tem que ter dito "sim" AGORA ("não é?", ruído ou silêncio não valem).
    if (conf && !sim) {
      Serial.printf("[AGENDA] %s: confirmado=true mas o usuário disse \"%s\" (não é um sim): não faço.\n", name.c_str(), g_tool_heard.c_str());
      return "NÃO foi feito: o usuário não confirmou (disse \"" + g_tool_heard + "\"). Diga que não mudou nada; se ele quiser, pergunte de novo.";
    }
    if (!conf) { pend_nome = name; pend_t = millis(); }
    else pend_nome = "";                         // confirmado: a próxima mudança pede de novo
  }
  if (name == "agenda_consultar") {
    int dias = a["dias"] | 1; if (dias < 1) dias = 1; if (dias > 14) dias = 14;
    display_show_agenda(60000);                  // mostra os cards enquanto ela fala
    return ponte_get("acao=agenda&inicio=" + pa(a, "inicio") + "&dias=" + dias);
  }
  if (name == "agenda_criar") {
    String q = "acao=criar&titulo=" + pa(a, "titulo") + "&data=" + pa(a, "data") + "&hora=" + pa(a, "hora") +
               "&dur=" + (int)(a["duracao_min"] | 60) + "&convidados=" + pa(a, "convidados") + "&local=" + pa(a, "local") +
               "&meet=" + ((a["meet"] | false) ? "1" : "0");
    if (!conf) return "NÃO foi criado. Repita título, dia, hora (e convidados) e pergunte se confirma; depois do sim, chame de novo com confirmado=true.";
    return ponte_acao(name, args, q, true, "Criado");
  }
  if (name == "agenda_excluir")
    return ponte_acao(name, args, "acao=excluir&titulo=" + pa(a, "titulo") + "&data=" + pa(a, "data") + "&hora=" + pa(a, "hora") +
                      "&quantos=" + pa(a, "quantos"), conf, "Apagad");
  if (name == "agenda_editar")
    return ponte_acao(name, args, "acao=editar&titulo=" + pa(a, "titulo") + "&data=" + pa(a, "data") + "&hora=" + pa(a, "hora") +
                      "&novo_titulo=" + pa(a, "novo_titulo") + "&nova_data=" + pa(a, "nova_data") + "&nova_hora=" + pa(a, "nova_hora") +
                      "&nova_dur=" + (int)(a["nova_duracao_min"] | 0), conf, "Alterado");
  if (name == "tarefa_criar") {                  // 07/12: anotou "comprar carvão" de uma conversa do jogo, sem perguntar
    if (!conf) return "NÃO foi criada. Repita a tarefa em poucas palavras e pergunte se confirma; depois do sim, chame de novo com confirmado=true.";
    return ponte_get("acao=tarefa_criar&titulo=" + pa(a, "titulo") + "&data=" + pa(a, "data"));
  }
  if (name == "tarefas_listar") return ponte_get("acao=tarefas");
  if (name == "tarefa_concluir") {
    if (!conf) return "NÃO foi concluída. Diga qual tarefa vai marcar como feita e pergunte se confirma; depois do sim, chame de novo com confirmado=true.";
    return ponte_get("acao=tarefa_concluir&titulo=" + pa(a, "titulo"));
  }
  if (name == "email_nao_lidos") return ponte_get("acao=emails");
  if (name == "email_ler") return ponte_get("acao=ler&busca=" + pa(a, "busca"));
  if (name == "email_enviar")
    return ponte_acao(name, args, "acao=enviar&para=" + pa(a, "para") + "&assunto=" + pa(a, "assunto") + "&texto=" + pa(a, "texto"),
                      conf, "E-mail enviado");
  if (name == "email_responder")
    return ponte_acao(name, args, "acao=responder&busca=" + pa(a, "busca") + "&texto=" + pa(a, "texto"), conf, "Resposta enviada");
  if (name == "contato_buscar") return ponte_get("acao=contato&nome=" + pa(a, "nome"));
  return "Função desconhecida.";
}
static bool is_ponte_tool(const String& n) {
  return n.startsWith("agenda_") || n.startsWith("email_") || n.startsWith("tarefa") || n == "contato_buscar";
}
#endif

static bool g_tools_off = false;                 // true = sessão sem a função de pesquisa (continuação de resposta)
static bool g_think_cfg = true;                  // false se o servidor recusar o thinkingConfig
static int g_lang_cfg = -1;                      // transcrição presa em pt-BR (languageCodes); 0 = servidor recusou (fica salvo)
static bool lang_cfg_on() {
  if (g_lang_cfg < 0) { Preferences pr; pr.begin("cfg", true); g_lang_cfg = pr.getInt("lang", 1); pr.end(); }
  return g_lang_cfg == 1;
}
static void lang_cfg_off() {
  g_lang_cfg = 0;
  Preferences pr; pr.begin("cfg", false); pr.putInt("lang", 0); pr.end();
  Serial.println("[Live] O servidor recusou languageCodes: transcrição volta ao automático (salvo).");
}
// Ferramentas da IA: Pesquisa Google + função para controlar a música do celular (Bluetooth).
static void add_live_tools(JsonDocument& d, bool with_search) {
  JsonArray tools = d["setup"]["tools"].to<JsonArray>();
  if (with_search) tools.add<JsonObject>()["googleSearch"].to<JsonObject>();
  JsonArray fns = tools.add<JsonObject>()["functionDeclarations"].to<JsonArray>();
  if (!with_search && !g_tools_off) {            // sem a Pesquisa Google ligada direto: pesquisa só quando precisar
    JsonObject fs = fns.add<JsonObject>();
    fs["name"] = "pesquisar_internet";
    fs["description"] = String("Pesquisa na internet fatos atuais: notícias, resultados de jogos, preços, eventos, clima ou hora de "
                        "OUTRAS cidades. NÃO use para hora, data ou clima de ") + g_city + " (já estão nas instruções), "
                        "nem para conversa, explicações ou conhecimento geral. NÃO use quando o usuário só contar algo sobre ele "
                        "(ex.: \"eu tenho o jogo X\", \"gosto de Y\", \"estou jogando Z\"): aí responda conversando, sem pesquisar.";
    fs["parameters"]["type"] = "OBJECT";
    JsonObject pq = fs["parameters"]["properties"]["pergunta"].to<JsonObject>();
    pq["type"] = "STRING";
    pq["description"] = "a pergunta completa a pesquisar, em português";
    fs["parameters"]["required"][0] = "pergunta";
  }
#ifdef AGENDA_URL
  if (!with_search && !g_tools_off) {            // Google Agenda, Tarefas e Gmail pela ponte (Apps Script na conta do usuário)
    struct tm t; String hoje = "";
    if (get_now(t)) { char iso[12]; strftime(iso, sizeof(iso), "%Y-%m-%d", &t); hoje = String(" Hoje é ") + iso + " (" + date_phrase(t) + ")."; }
    // declara uma função: nome, descrição, parâmetros "nome:TIPO:descrição" (TIPO = S texto, I número, B sim/não; * = obrigatório)
    auto fn = [&](const char* nome, String desc, std::initializer_list<const char*> ps) {
      JsonObject f = fns.add<JsonObject>();
      f["name"] = nome;
      f["description"] = desc;
      if (ps.size() == 0) return;
      f["parameters"]["type"] = "OBJECT";
      JsonObject pr = f["parameters"]["properties"].to<JsonObject>();
      JsonArray req = f["parameters"]["required"].to<JsonArray>();
      for (const char* s : ps) {
        String p = s;
        int a1 = p.indexOf(':'), a2 = p.indexOf(':', a1 + 1);
        String n = p.substring(0, a1); char ty = p[a1 + 1]; bool obrig = p[a1 + 2] == '*';
        if (n.length() == 0) continue;
        pr[n]["type"] = ty == 'I' ? "INTEGER" : ty == 'B' ? "BOOLEAN" : "STRING";
        if (a2 > 0) pr[n]["description"] = p.substring(a2 + 1);
        if (obrig) req.add(n);
      }
    };
    const String CONF = " Chame logo com o que o usuário disse (parte do título basta; NÃO pergunte antes o título exato nem a hora): "
                        "com confirmado=false a função mostra o que vai fazer; diga isso e pergunte \"confirma?\"; só depois de um "
                        "sim claro chame de novo igual, com confirmado=true. Na dúvida, pergunte de novo.";
    fn("agenda_consultar", String("Lista os compromissos do Google Agenda do usuário. Use para \"o que eu tenho hoje/amanhã/sexta/"
       "essa semana\" e \"qual meu próximo compromisso\" (aí dias=7).") + hoje,
       {"inicio:S*:primeiro dia AAAA-MM-DD", "dias:I:quantos dias (1 a 14)"});
    fn("agenda_criar", String("Cria um compromisso no Google Agenda. ANTES, repita título, dia, hora e convidados (nome e e-mail) e "
       "pergunte se confirma; só chame com confirmado=true depois do sim. Para reunião com alguém, chame antes contato_buscar e "
       "ponha o e-mail em convidados (o Google manda o convite). Reunião online: meet=true cria o link do Google Meet.") + hoje,
       {"titulo:S*", "data:S*:AAAA-MM-DD", "hora:S:HH:MM (vazio = dia todo)", "duracao_min:I:minutos (padrão 60)",
        "convidados:S:e-mails separados por vírgula", "local:S:local", "meet:B:true para criar link do Google Meet",
        "confirmado:B*:true só depois do sim"});
    fn("agenda_excluir", String("Apaga compromisso do Google Agenda (apagar, excluir, cancelar, tirar). NUNCA use agenda_criar para "
       "isso. Sem nome (\"o compromisso de amanhã\"): titulo=\"compromisso\" e a data; não pergunte o título antes.") + CONF + hoje,
       {"titulo:S*:título ou parte dele", "data:S:AAAA-MM-DD (vazio = procura de hoje até 30 dias)", "hora:S:HH:MM se houver mais de um", "quantos:S:um ou todos (se houver iguais)",
        "confirmado:B*:true só depois do sim"});
    fn("agenda_editar", String("Muda um compromisso do Google Agenda: remarcar dia/hora, mudar duração ou título (\"muda o dentista "
       "para 16h\", \"passa a reunião para sexta\"). Chame logo com o título (e a data, se o usuário disser): o script acha o "
       "compromisso sozinho; NÃO pergunte ao usuário a data, o horário atual nem o título. Sem nome (\"o compromisso de hoje\", "
       "\"meu compromisso de amanhã\"): chame com titulo=\"compromisso\" e a data; se o dia tiver um só, o script acha. Hora sem \"da manhã\" (ex.: \"8 horas\") que já passou "
       "hoje = da noite (20:00). Na pergunta de confirmação diga a hora em 24 h (\"21h\", não \"9 horas\").") + CONF + hoje,
       {"titulo:S*:título ou parte dele", "data:S:dia atual do compromisso AAAA-MM-DD (vazio = procura de hoje até 30 dias)", "hora:S:hora atual, só se houver mais de um",
        "novo_titulo:S", "nova_data:S:AAAA-MM-DD", "nova_hora:S:HH:MM", "nova_duracao_min:I", "confirmado:B*:true só depois do sim"});
    fn("tarefa_criar", String("Cria uma tarefa no Google Tarefas (\"me lembra de comprar café\", \"anota: estudar cálculo\"). "
       "SEMPRE pergunte \"confirma?\" antes; só chame com confirmado=true depois do sim.") + hoje,
       {"titulo:S*", "data:S:AAAA-MM-DD (opcional)", "confirmado:B*:true só depois do sim"});
    fn("tarefas_listar", "Lista as tarefas pendentes do Google Tarefas do usuário.", {});
    fn("tarefa_concluir", "Marca uma tarefa pendente como concluída (\"já comprei o café\"). SEMPRE pergunte \"confirma?\" antes.",
       {"titulo:S*:título ou parte dele", "confirmado:B*:true só depois do sim"});
    fn("contato_buscar", "Acha o e-mail de uma pessoa pelo nome (contatos do usuário ou e-mails trocados). Use antes de convidar "
       "ou mandar e-mail para alguém.", {"nome:S*:nome ou apelido"});
    fn("email_nao_lidos", "Diz quantos e-mails não lidos o usuário tem no Gmail e de quem são os mais recentes.", {});
    fn("email_ler", "Lê o e-mail mais recente de um remetente ou assunto, para resumir em poucas frases.",
       {"busca:S*:remetente ou palavras do assunto"});
    fn("email_enviar", String("Envia um e-mail pelo Gmail do usuário. Ache o e-mail com contato_buscar antes.") + CONF +
       " Na confirmação, leia o destinatário, o assunto e o texto.",
       {"para:S*:e-mail do destinatário", "assunto:S*", "texto:S*:texto completo, como o usuário pediu", "confirmado:B*:true só depois do sim"});
    fn("email_responder", String("Responde o e-mail mais recente de um remetente ou assunto.") + CONF +
       " Na confirmação, diga para quem vai e leia o texto.",
       {"busca:S*:remetente ou assunto do e-mail a responder", "texto:S*:texto da resposta", "confirmado:B*:true só depois do sim"});
  }
#endif
  if (!g_mu.conn) return;                        // sem celular conectado: não precisa da função de música
  JsonObject fd = fns.add<JsonObject>();
  fd["name"] = "controlar_musica";
  fd["description"] = "Controla a música que o celular do usuário está tocando pelo Bluetooth do Voyager.";
  fd["parameters"]["type"] = "OBJECT";
  JsonObject ac = fd["parameters"]["properties"]["acao"].to<JsonObject>();
  ac["type"] = "STRING";
  ac["description"] = "pausar, tocar (continuar), proxima (pular) ou anterior (voltar)";
  JsonArray en = ac["enum"].to<JsonArray>();
  en.add("pausar"); en.add("tocar"); en.add("proxima"); en.add("anterior");
  fd["parameters"]["required"][0] = "acao";
}

static String live_setup_json(const char* model, const String& instruction, bool with_search) {
  JsonDocument d(&g_psram_alloc);
  d["setup"]["model"] = String("models/") + model;
  d["setup"]["generationConfig"]["responseModalities"][0] = "AUDIO";
  d["setup"]["generationConfig"]["speechConfig"]["voiceConfig"]["prebuiltVoiceConfig"]["voiceName"] = LIVE_VOICE;
  d["setup"]["systemInstruction"]["parts"][0]["text"] = instruction;
  d["setup"]["outputAudioTranscription"].to<JsonObject>();
  if (g_think_cfg) {
    d["setup"]["generationConfig"]["thinkingConfig"]["thinkingBudget"] = 0;      // sem raciocínio: responde direto
    d["setup"]["generationConfig"]["thinkingConfig"]["includeThoughts"] = false; // não manda o texto do raciocínio
  }
  add_live_tools(d, with_search);
  String s;
  serializeJson(d, s);
  return s;
}

// Histórico da conversa atual (zerado quando volta a esperar a wake word)
static String g_hist_user[CONVERSA_MAX_TURNOS], g_hist_model[CONVERSA_MAX_TURNOS];
static int g_hist_n = 0;
static void hist_clear() { g_hist_n = 0; g_bot_prev = ""; }
static void hist_add(const String& u, const String& m) {
  if (u.length() == 0 || m.length() == 0) return;
  if (g_hist_n == CONVERSA_MAX_TURNOS) {
    for (int i = 1; i < CONVERSA_MAX_TURNOS; i++) { g_hist_user[i - 1] = g_hist_user[i]; g_hist_model[i - 1] = g_hist_model[i]; }
    g_hist_n--;
  }
  g_hist_user[g_hist_n] = u; g_hist_model[g_hist_n] = m; g_hist_n++;
  g_bot_prev = m;
}

static String live_input_json(const char* model, const String& text) {
  JsonDocument d(&g_psram_alloc);
  if (strstr(model, "2.5")) {                    // 2.5: turno completo via clientContent (com o histórico da conversa)
    JsonArray turns = d["clientContent"]["turns"].to<JsonArray>();
    for (int i = 0; i < g_hist_n; i++) {
      JsonObject u = turns.add<JsonObject>(); u["role"] = "user";  u["parts"][0]["text"] = g_hist_user[i];
      JsonObject m = turns.add<JsonObject>(); m["role"] = "model"; m["parts"][0]["text"] = g_hist_model[i];
    }
    JsonObject t = turns.add<JsonObject>();
    t["role"] = "user";
    t["parts"][0]["text"] = text;
    d["clientContent"]["turnComplete"] = true;
  } else {                                       // 3.x: texto em tempo real
    d["realtimeInput"]["text"] = text;
  }
  String s;
  serializeJson(d, s);
  return s;
}

// Precisa de Pesquisa Google? (fatos que mudam com o tempo). Sem busca a resposta sai mais rápido.
bool needs_search(String c) {
  c.toLowerCase();
  static const char* const k[] = {
    "lanç", "lanc", "notícia", "noticia", "hoje", "ontem", "agora", "atual", "último", "ultimo", "última", "ultima",
    "recente", "novo ", "nova ", "preço", "preco", "custa", "cotação", "cotacao", "dólar", "dolar", "bitcoin",
    "placar", "jogo do", "jogo de", "campeonato", "ganhou", "venceu", "eleição", "eleicao", "presidente", "prefeito",
    "governador", "já saiu", "ja saiu", "saiu", "quando sai", "quando vai", "estreia", "estréia", "202", "ainda",
    "morreu", "está vivo", "resultado", "tabela", "clima", "tempo em", "previsão", "quem é o", "quem é a", "semana"
  };
  for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) if (c.indexOf(k[i]) >= 0) return true;
  return false;
}

// Pesquisa: assim que a IA pede pesquisar_internet, já abre (em segundo plano) a sessão do Live com a
// Pesquisa Google; a sessão da voz é encerrada e a resposta vem só por essa sessão.
static MiniWS g_srch_ws;
static volatile int g_srch_state = 0;            // 0 nada, 1 conectando, 2 pronta, -1 falhou
static String g_srch_setup;
static unsigned long g_srch_t0 = 0;
static void srch_pre_task(void*) {
  bool ok = false;
  static uint8_t* buf = nullptr;
  if (!buf) buf = (uint8_t*)ps_malloc(16384);
  g_srch_ws.use_hook = false;
  if (buf && g_srch_ws.connect(LIVE_HOST, String(LIVE_PATH) + GEMINI_API_KEY)) {
    if (g_srch_ws.send_text(g_srch_setup)) {
      size_t len = 0; bool ovf = false;
      unsigned long ts = millis();
      while (millis() - ts < LIVE_SETUP_TIMEOUT_MS) {
        int op = g_srch_ws.read_message(buf, 16383, len, ovf, LIVE_SETUP_TIMEOUT_MS);
        if (op == 8 || op < 0) break;
        if (ovf) continue;
        buf[len] = 0;
        if (strstr((const char*)buf, "setupComplete")) { ok = true; break; }
      }
    }
    if (!ok) g_srch_ws.c.stop();
  }
  g_srch_ws.use_hook = true;
  Serial.printf("[Live] Sessão da pesquisa %s em %lu ms.\n", ok ? "pronta" : "falhou", millis() - g_srch_t0);
  g_srch_state = ok ? 2 : -1;
  vTaskDelete(nullptr);
}
static String live_setup_json(const char* model, const String& instruction, bool with_search);
static String live_base_instruction();
static void srch_pre_start() {
  if (g_srch_state == 1) return;
  if (g_srch_state == 2) g_srch_ws.close();      // sobrou de uma resposta que falhou
  g_srch_setup = live_setup_json(LIVE_MODELS[0], live_base_instruction() +
      "Use a Pesquisa Google para confirmar fatos que possam ter mudado com o tempo e não invente. "
      "Não diga que vai pesquisar nem peça um instante: já comece pela resposta. "
      "Se pedirem notícias, cite duas ou três manchetes concretas (o que aconteceu, quem e onde), "
      "sem resumos genéricos; nesse caso pode usar até quatro frases.", true);
  g_srch_state = 1;
  g_srch_t0 = millis();
  if (xTaskCreatePinnedToCore(srch_pre_task, "live_srch", 14336, nullptr, 1, nullptr, 0) != pdPASS) g_srch_state = -1;
}
// Responde a pergunta pela sessão já aberta. false = não estava pronta (aí usa o caminho normal).
static bool srch_answer(const String& q) {
  unsigned long tw = millis();
  while (g_srch_state == 1 && millis() - tw < LIVE_SETUP_TIMEOUT_MS + 2000) delay(10);
  if (g_srch_state != 2) { g_srch_state = 0; return false; }
  g_srch_state = 0;
  void live_receive_fwd(MiniWS&, const String&);
  live_receive_fwd(g_srch_ws, q);
  return true;
}
// Descarta a sessão de pesquisa aberta à toa (a IA pediu pesquisa, mas era só ruído/música).
static void srch_abort() {
  unsigned long tw = millis();
  while (g_srch_state == 1 && millis() - tw < LIVE_SETUP_TIMEOUT_MS + 2000) delay(10);   // a tarefa ainda está conectando
  if (g_srch_state == 2) g_srch_ws.close();
  g_srch_state = 0;
}

// Recebe a resposta do Live (áudio + transcrições) e toca em streaming no WROOM.
static void live_receive(MiniWS& ws, LiveResult& r, bool search, bool stream, unsigned long t0, unsigned long& t_first) {
  size_t len = 0;
  bool ovf = false;
  unsigned long ts = millis();
  while (!r.turn_complete && !stx.failed && millis() - ts < LIVE_TOTAL_TIMEOUT_MS) {
    // antes do 1º áudio espera até 15 s (busca); depois, 1,5 s sem dados = fim da fala
    uint32_t wait_ms = LIVE_END_IDLE_MS;
    if (r.pcm_len == 0) {                      // ainda sem áudio: limite para o 1º áudio
      uint32_t lim = search ? LIVE_FIRST_AUDIO_SEARCH_MS : LIVE_FIRST_AUDIO_MS;
      if (r.thinking) lim += LIVE_THINK_EXTRA_MS;
      if (r.said.length()) lim += 5000;          // já está respondendo (texto chegou): o áudio vem, só a rede está lenta
      uint32_t el = millis() - ts;
      if (el >= lim) { Serial.printf("[Live] Sem áudio em %u ms; desistindo deste modelo.\n", (unsigned)lim); break; }
      wait_ms = lim - el;
    }
    int op = ws.read_message(json_buffer, JSON_BUF_BYTES, len, ovf, wait_ms);
    if (op == 8) {
      Serial.printf("[Live] Servidor fechou (código %u: %s)\n", ws.close_code, ws.close_reason.c_str());
      if (r.pcm_len > 0 && ws.close_code != 1000) r.server_cut = true;
      break;
    }
    if (op < 0) {
      if (r.pcm_len > 0) {
        r.turn_complete = true; r.end_reason = "pausa do servidor";
        String t = r.said; t.trim();
        char last = t.length() ? t[t.length() - 1] : '.';
        if (last != '.' && last != '!' && last != '?') r.server_cut = true;   // parou no meio da frase (rede caiu): continua depois
      }
      else Serial.println("[Live] Timeout esperando resposta.");
      break;
    }
    if (ovf) { Serial.println("[Live] Mensagem maior que o buffer, ignorada."); continue; }
    { static size_t maior = 0; if (len > maior + maior / 4 && len > 32768) { maior = len; if (LOG_DETALHADO) Serial.printf("[Live] maior mensagem até agora: %u KB (buffer %u KB)\n", (unsigned)(len / 1024), (unsigned)(JSON_BUF_BYTES / 1024)); } }
    json_buffer[len] = 0;
    {                                          // diagnóstico: mensagens de controle (sem áudio/transcrição)
      const char* js = (const char*)json_buffer;
      if (LOG_DETALHADO && len > 40 && !strstr(js, "inlineData") && !strstr(js, "Transcription") && !strstr(js, "sessionResumption"))
        Serial.printf("[Live] Msg: %.160s\n", js);
    }
    live_process((const char*)json_buffer, r);
    if (r.tool_pending) {                      // executa a função e devolve o resultado para a IA continuar
      r.tool_pending = false;
      String res;
      if (r.tool_name == "controlar_musica") {
        if (!r.streamed && !stx.active && r.pcm_len > 0) { r.pcm_len = 0; r.said = ""; }   // "Música pausada." só uma vez
        res = music_tool(r.tool_acao);
        r.tool_ran = true;
        // Já começou a tocar a fala dela antes da função ("Música retomada."): avisa para não repetir.
        if (r.streamed || stx.active) res += " Você JÁ confirmou em voz: não diga mais nada.";
        else res += " Confirme em no máximo três palavras (ex.: \"Pausei.\", \"Tocando.\").";
      }
#ifdef AGENDA_URL
      else if (is_ponte_tool(r.tool_name)) {
        // O que ela falou ANTES da função ("vou mudar... confirma?") ainda não tocou: descarta, para não falar duas vezes.
        if (!r.streamed && !stx.active && r.pcm_len > 0) {
          if (LOG_DETALHADO) Serial.printf("[Live] Fala antes da função descartada (%.60s)\n", r.said.c_str());
          r.pcm_len = 0; r.said = "";
        }
        g_tool_heard = r.heard;
        String hh = r.heard; hh.toLowerCase();
        bool fala_email = hh.indexOf("mail") >= 0 || hh.indexOf("correio") >= 0 || hh.indexOf("mensage") >= 0 || hh.indexOf("gmail") >= 0;
        if (r.tool_name.startsWith("email_") && !fala_email && g_bot_prev.indexOf("-mail") < 0) {
          // Com música tocando ela "ouviu" francês e abriu os e-mails sozinha: e-mail só quando o usuário fala de e-mail.
          Serial.printf("[Live] %s bloqueada: o usuário não falou de e-mail (ouviu \"%s\").\n", r.tool_name.c_str(), r.heard.c_str());
          res = "NÃO execute: o usuário não pediu nada de e-mail. Diga só \"Não entendi, pode repetir?\"";
        } else
        res = ponte_tool(r.tool_name, r.tool_args);
        r.tool_ran = true;
        g_tool_res_turno = res;
      }
#endif
      else if (r.tool_name == "pesquisar_internet") {
        // A pesquisa pela API de texto não é mais grátis (Gemini 3 sem Google no plano gratuito; o 2.5 saiu).
        // A Pesquisa Google do Live continua grátis: uma sessão Live COM Pesquisa Google responde a pergunta.
        Serial.printf("[Live] Vai pesquisar: %s\n", r.tool_acao.c_str());
        g_search_q = r.tool_acao;
        srch_pre_start();                      // já vai abrindo a sessão com a Pesquisa Google
        // Encerra esta sessão aqui: senão a IA começava a responder de cabeça antes da pesquisa.
        r.turn_complete = true; r.end_reason = "pesquisa";
        break;
      }
      else if (r.tool_name == "mostrar_clima") {   // (não é mais declarada; fica por segurança)
        g_show_wx_after = true;
        res = "Ok.";
      } else res = "Função desconhecida.";
      Serial.printf("[Live] Função %s(%s): %.160s%s\n", r.tool_name.c_str(), r.tool_acao.c_str(), res.c_str(), res.length() > 160 ? "..." : "");
      JsonDocument d(&g_psram_alloc);
      JsonObject fr = d["toolResponse"]["functionResponses"].add<JsonObject>();
      fr["id"] = r.tool_id;
      fr["name"] = r.tool_name;
      fr["response"]["result"] = res;
      String o;
      serializeJson(d, o);
      ws.send_text(o);
      ts = millis();                           // a resposta em voz vem depois da função
    }
    if (r.pcm_len > 0 && t_first == 0) t_first = millis() - t0;
    if (!stx.active && !r.ruido) {               // ouviu só ruído/música? não fala nada (nem "Não entendi")
      String h = r.heard; h.trim(); h.toLowerCase();
      String sd = r.said; sd.trim(); sd.toLowerCase();
      String hl = h;                             // tira as marcas de ruído e vê se sobrou alguma palavra ("sim. <noise>" = "sim")
      for (const char* m : {"<noise>", "[noise]", "?noise?", "(noise)", "noise"}) hl.replace(m, " ");
      bool tem_palavra = false;
      for (size_t i = 0; i < hl.length(); i++) { uint8_t ch = hl[i]; if (isalpha(ch) || ch >= 0xC0) { tem_palavra = true; break; } }
      bool h_ruido = !tem_palavra && (h.indexOf("noise") >= 0 || h.startsWith("[") || h.startsWith("<"));
      if (r.heard.length() && (is_foreign_script(r.heard) || is_foreign_latin(r.heard))) h_ruido = true;   // só PT-BR vale   // "김진.": ruído virou coreano/chinês -> não responde (ela inventava)
      bool s_nao_entendi = sd.startsWith("não entendi") && sd.length() < 24;   // a instrução manda dizer isso no ruído
      if (h_ruido || s_nao_entendi) {
        r.ruido = true;
        Serial.printf("[Live] Só ruído (ouviu \"%s\", ia dizer \"%s\"); resposta descartada.\n", r.heard.c_str(), r.said.c_str());
        break;
      }
    }
    // espera a transcrição chegar antes de tocar (até 0,6 s depois do 1º áudio), para poder descartar o "Não entendi"
    bool transcr_ok = r.turn_complete || r.said.length() >= 12 ||
                      (t_first > 0 && millis() - t0 > t_first + 250);   // era 600 ms: começa a tocar antes
    // Ela às vezes diz "foi alterado/apagado/enviado" ANTES de chamar a função (e às vezes nem chama).
    // Fala assim sem função executada não começa a tocar: se a função vier, essa fala é descartada.
    bool segura = false;
    if (!r.tool_ran && !r.turn_complete && !stx.active) {
      // Turno de resposta a um "confirma?": quase sempre vem uma função; só toca depois dela (ou no fim do turno).
      String bp = g_bot_prev; bp.toLowerCase();
      if (bp.indexOf("confirma") >= 0) segura = true;
      // Pedido de agenda/e-mail ("muda a prova...", "apaga..."): ela falava um "confirma?" de cabeça e depois outro
      // com o resultado da função. Só toca depois da função (ou no fim do turno, se não houver função).
      String hu = String(" ") + r.heard + " "; hu.toLowerCase();
      bool forte = false, fraco = false, quando = false;
      for (const char* w : {"compromisso", "agenda", "remarca", "apaga", "exclui", "e-mail", "email", "evento", "reunião"})
        if (hu.indexOf(w) >= 0) { forte = true; break; }
      for (const char* w : {"muda", "mude", "altera", "altere", "edita", "cria", "marca", "passa", "cancela", "tira "})
        if (hu.indexOf(w) >= 0) { fraco = true; break; }
      for (const char* w : {" para as ", " pra as ", " às ", " as ", " hora", " dia ", "amanhã", " hoje"})
        if (hu.indexOf(w) >= 0) { quando = true; break; }
      if (forte || (fraco && quando)) segura = true;
      if (g_mu.conn) for (const char* w : {"toca", "pausa", "pause", "pula", "próxima", "proxima", "volta", "música", "musica", "anterior"})
        if (hu.indexOf(w) >= 0) { segura = true; break; }   // comando de música: fala só depois da função
      String sd = r.said; sd.toLowerCase();
      for (const char* w : {"foi editad", "foi alterad", "foi apagad", "foi excluíd", "foi removid", "foi criad", "foi marcad",
                            "foi remarcad", "foi enviad", "foi respondid", "foi cancelad", "pronto", "feito", "criado", "alterado", "apagado",
                            "editado", "enviado", "removido", "excluído", "remarcado", "agendado", "marcado para", "já mudei", "já apaguei",
                            "já criei", "já enviei", "alterei", "apaguei", "criei", "enviei", "remarquei", "editei"})
        if (sd.indexOf(w) >= 0) { segura = true; break; }
    }
    if (stream && transcr_ok && !segura) {
      if (!stx.active && r.pcm_len > 0 && (r.pcm_len >= STREAM_PREBUFFER_BYTES || r.turn_complete)) {
        stream_begin(out_buffer, r.rate);
        ws_idle_hook = stream_pump;
        r.streamed = true;
      }
      if (stx.active) { stx.avail = r.pcm_len; stream_pump(); }
    }
  }
  if (is_weather_question(r.heard)) g_show_wx_after = true;   // perguntou do clima: tela Clima depois da fala

}

// Personalidade e regras do Voyager (iguais em todos os modos).
static String live_base_instruction() {
  return String("Você é ") + ASSISTANT_NAME + ", a VOYAGER-1, Assistente Virtual de Mesa, cujo lema é \"sua voz vai mais longe\" "
                    "(inspirado no Disco de Ouro das sondas Voyager); só fale do lema ou da sua origem se perguntarem. " + build_context() +
                    "Fale sempre em português do Brasil, com voz natural, simpática e direta. "
                    "O usuário fala SOMENTE português do Brasil: se o que você ouvir estiver em outra língua (inglês, espanhol, "
                    "francês...), é música ou TV ao fundo, não ele; não responda nem chame nenhuma função. "
                    "Responda em no máximo duas frases curtas, a não ser que o usuário peça para explicar ou detalhar. "
                    "Não leia links, símbolos nem listas. "
                    "Sempre responda em voz, mesmo quando o usuário só fizer um comentário (aí responda com uma frase curta e simpática). "
                    "NUNCA termine a resposta com pergunta, a não ser que o usuário tenha pedido algo que exige resposta dele "
                    "(ele pediu para você perguntar algo, um quiz, ou faltou uma informação essencial para responder). "
                    "Quando precisar perguntar algo ao usuário, a pergunta deve ser a ÚLTIMA frase da resposta. "
                    "Proibido: perguntas de cortesia ou puxar assunto, como \"Deu pra entender?\", \"Posso ajudar em algo mais?\", "
                    "\"Como está o tempo por aí?\", \"Em que posso ser útil?\". "
                    "Só fale de tempo, clima, chuva ou temperatura se o usuário perguntar sobre isso; NUNCA acrescente avisos ou "
                    "lembretes do tempo em respostas de outros assuntos (agenda, e-mail, tarefas, música, conversa). "
                    "Mudar a agenda ou enviar e-mail: SEMPRE diga antes o que vai fazer e pergunte se confirma; só faça depois do sim. "
                    "Para editar ou apagar: chame a função PRIMEIRO sem confirmado (prévia) e, na pergunta, use o nome e a hora que a "
                    "função devolveu, nunca as palavras do usuário (ele pode ter falado errado). "
                    "A pergunta de confirmação é curta, uma frase só: \"Prova de Programação às 21h, confirma?\". "
                    "Se ele responder não (\"não\", \"no\", \"deixa\", \"cancela\"), diga só \"Tudo bem, não mudei nada.\" e não chame função. "
                    "Quando for chamar uma função, não fale nada antes: chame, espere o resultado e fale UMA vez só. "
"" + music_context();
}

// answer=true: o Live responde à pergunta (busca opcional, só nos modelos 2.5).
// answer=false: o Live só lê o texto em voz alta.
// stream=true: começa a tocar no WROOM enquanto o áudio ainda está chegando.
bool live_speak(const String& text, bool answer, bool want_search, bool stream, LiveResult& r, const String& local_data = "") {
  if (!ensure_wifi()) return false;

  // sempre começa pelo 1º modelo (o mais rápido); o 1º ganha uma 2ª tentativa se o servidor falhar
  // Ordem dos modelos: respostas locais (sem busca) tentam primeiro o 3.8 Live, que não "pensa" antes de falar;
  // o resto começa pelo 2.5 (com busca), que ganha uma 2ª tentativa se o servidor falhar.
  int order[8], no = 0;
  if (local_data.length() && LOCAL_LIVE_MODEL > 0) order[no++] = LOCAL_LIVE_MODEL;   // 0 = usa a ordem normal (2.5)
  order[no++] = 0;
  for (int i = 1; i < N_LIVE_MODELS && no < 8; i++)            // se o 1º falhar, tenta logo o outro 2.5 (outro servidor)
    if (!(local_data.length() && LOCAL_LIVE_MODEL > 0 && i == LOCAL_LIVE_MODEL)) order[no++] = i;
  if (no < 8) order[no++] = 0;                                  // e por último o 1º de novo
  for (int k = 0; k < no; k++) {
    int m = order[k];
    const char* model = LIVE_MODELS[m];
    bool search = answer && want_search && local_data.length() == 0 && strstr(model, "2.5") && k == 0;   // repetição = sem busca (mais rápida)
    r = LiveResult();
    stx = Streamer();

    String instruction;
    if (answer) {
      g_ctx_no_wx = local_data.length() > 0;     // com dado local, o contexto não leva hoje+amanhã (senão ela fala os dois)
      instruction = live_base_instruction();
      g_ctx_no_wx = false;
      if (local_data.length())
        instruction += "Para esta pergunta, responda usando exatamente estes dados medidos agora, sem pesquisar e sem inventar: " +
                       local_data + " Fale só o que foi perguntado (o dia e o período pedidos), sem acrescentar outros dias. "
                       "Se perguntarem quantos graus está ou faz hoje (ou agora), diga primeiro a temperatura atual e depois a máxima e a mínima de hoje. ";
      instruction += search ? "Use a Pesquisa Google para confirmar fatos que possam ter mudado com o tempo e não invente. "
                              "Se pedirem notícias, cite duas ou três manchetes concretas (o que aconteceu, quem e onde), "
                              "sem resumos genéricos; nesse caso pode usar até quatro frases."
                            : "Se a resposta depender de fatos muito recentes que você não conhece, diga que não tem certeza.";
    } else {
      instruction = String("Você é ") + ASSISTANT_NAME + ", uma assistente de voz de mesa. "
                    "Fale sempre em português do Brasil, com voz natural e simpática. "
                    "Sua tarefa é só comunicar ao usuário a informação que receber, com as mesmas palavras e números, "
                    "do começo ao fim, sem acrescentar fatos nem fazer perguntas.";
    }

    unsigned long t0 = millis();
    Serial.printf("[Live] %s (%s%s)\n", model, answer ? "responde" : "lê", search ? " + busca" : "");
    MiniWS ws;
    if (!ws.connect(LIVE_HOST, String(LIVE_PATH) + GEMINI_API_KEY)) continue;
    unsigned long t_conn = millis() - t0;
    if (!ws.send_text(live_setup_json(model, instruction, search))) { ws.close(); continue; }

    size_t len = 0;
    bool ovf = false, ready = false;
    unsigned long ts = millis();
    while (millis() - ts < LIVE_SETUP_TIMEOUT_MS) {
      int op = ws.read_message(json_buffer, JSON_BUF_BYTES, len, ovf, LIVE_SETUP_TIMEOUT_MS);
      if (op == 8 || op < 0) break;
      json_buffer[len] = 0;
      if (strstr((const char*)json_buffer, "setupComplete")) { ready = true; break; }
    }
    if (!ready) {
      Serial.printf("[Live] Setup não aceito (código %u: %s)\n", ws.close_code, ws.close_reason.c_str());
      ws.close();
      if (g_think_cfg) { g_think_cfg = false; k--; Serial.println("[Live] Repetindo sem thinkingConfig."); }
      continue;
    }
    unsigned long t_setup = millis() - t0;

    String input = answer ? text : (String("Informação para comunicar: ") + text);
    if (!ws.send_text(live_input_json(model, input))) { ws.close(); continue; }

    unsigned long t_first = 0;
    live_receive(ws, r, search, stream, t0, t_first);
    ws_idle_hook = nullptr;
    ws.close();
    if (g_search_q.length()) {                   // a IA pediu pesquisa: responde pela sessão com Google
      String q = g_search_q; g_search_q = "";
      if (r.streamed) { stx.avail = r.pcm_len; stream_finish(); }
      if (!srch_answer(q)) Serial.println("[Live] Pesquisa falhou.");
      return true;
    }
    unsigned long t_done = millis() - t0;

    if (LOG_DETALHADO) Serial.printf("[Live] Tempos: conexão=%lu ms | setup=%lu ms | 1º áudio=%lu ms | resposta completa=%lu ms | fim por %s%s\n",
                  t_conn, t_setup, t_first, t_done, r.end_reason, r.used_search ? " | usou Pesquisa Google" : "");
    if (r.said.length()) Serial.printf("%s: %s\n", ASSISTANT_NAME, r.said.c_str());

    if (r.streamed) {                            // já está tocando: termina o envio
      preferred_live = m;
      stx.avail = r.pcm_len;
      bool ok = stream_finish();
      if (LOG_DETALHADO) Serial.printf("[Live] Áudio: %.1f s a %u Hz (streaming)%s\n", (float)(r.pcm_len / 2) / (float)r.rate,
                    (unsigned)r.rate, r.truncated ? " | CORTADO" : "");
      return ok;
    }
    if (r.pcm_len >= 2000) {
      preferred_live = m;
      r.pcm_len &= ~(size_t)1;
      return true;
    }
    Serial.println("[Live] Sem áudio na resposta; tentando o próximo modelo.");
  }
  return false;
}

// Manda a pergunta pela sessão de pesquisa já aberta e toca a resposta em streaming.
void live_receive_fwd(MiniWS& ws, const String& q) {
  LiveResult r;
  stx = Streamer();
  unsigned long t0 = millis(), t_first = 0;
  if (ws.send_text(live_input_json(LIVE_MODELS[0], q))) live_receive(ws, r, true, true, t0, t_first);
  ws_idle_hook = nullptr;
  ws.close();
  r.said.trim();
  if (r.said.length()) Serial.printf("%s: %s\n", ASSISTANT_NAME, r.said.c_str());
  if (r.streamed) { stx.avail = r.pcm_len; stream_finish(); }
  else if (r.pcm_len >= 2000) send_audio_to_wroom(out_buffer, r.pcm_len & ~(size_t)1, r.rate);
  Serial.printf("[LAT] pesquisa: 1º áudio %lu ms depois de mandar a pergunta%s\n", t_first, r.used_search ? " (usou Pesquisa Google)" : "");
}

// ----------------------------- FALAR ---------------------------------

// Lê um texto pronto em voz alta: Live (ilimitado) e, se falhar, Gemini TTS.
bool say_text(const String& texto_bruto) {
  String texto = sanitize_for_tts(texto_bruto);
  if (texto.length() == 0) return false;
  Serial.printf("[S3] Falando: %s\n", texto.c_str());

  LiveResult r;
  bool ok = live_speak(texto, false, false, true, r);
  if (r.streamed) return ok;
  if (ok) { g_first_audio_ms = millis(); return send_audio_to_wroom(out_buffer, r.pcm_len, r.rate); }

  Serial.println("[S3] Live indisponível; usando Gemini TTS (cota de 10 por dia).");
  size_t off = 0, len = 0;
  uint32_t rate = OUT_RATE;
  if (!gemini_synthesize(texto, off, len, rate)) return false;
  g_first_audio_ms = millis();
  return send_audio_to_wroom(out_buffer + off, len, rate);
}

// Responde a uma pergunta: Live (com busca só quando precisa); reserva = Gemini texto + say_text.
static String g_last_said;                        // o que o Voyager acabou de falar

bool answer_question(const String& pergunta, const String& local_data = "") {
  LiveResult r;
  bool busca = local_data.length() == 0 && needs_search(pergunta);
  bool ok = live_speak(pergunta, true, busca, true, r, local_data);
  g_last_said = r.said;
  g_last_said.trim();
  if (ok) hist_add(pergunta, g_last_said);
  if (ok && r.streamed && r.server_cut && g_last_said.length() > 0) {   // cortou no meio: pede para continuar
    Serial.println("[Live] Resposta cortada pelo servidor; continuando de onde parou...");
    LiveResult r2;
    g_tools_off = true;                          // a continuação não pode chamar a pesquisa de novo
    bool okc = live_speak("Continue exatamente de onde você parou, sem repetir o que já disse e sem introdução.", true, false, true, r2);
    g_tools_off = false;
    g_search_q = "";
    if (okc) {
      String resto = r2.said; resto.trim();
      g_last_said += " " + resto;
      if (g_hist_n > 0) g_hist_model[g_hist_n - 1] = g_last_said;
    }
    return ok;
  }
  if (r.streamed) return ok;
  if (ok) { g_first_audio_ms = millis(); return send_audio_to_wroom(out_buffer, r.pcm_len, r.rate); }
  if (local_data.length()) return say_text(local_data);   // reserva: lê os dados locais

  Serial.println("[S3] Live falhou; usando Gemini texto como reserva.");
  String resposta = ask_gemini(pergunta);
  if (resposta.length() == 0) return false;
  return say_text(resposta);
}

// ===================== MODO ÁUDIO DIRETO (sem Groq no comando) =====================
// Enquanto o usuário fala, uma tarefa no núcleo 0 já abre o WebSocket do Live e manda o setup.
// Quando a gravação termina, o áudio vai direto ao Gemini, que entende a fala e responde em voz.
static MiniWS g_pre_ws;
static volatile int g_pre_state = 0;            // 0 parado, 1 conectando, 2 pronto, -1 falhou
static unsigned long g_pre_t0 = 0, g_pre_ready_ms = 0;
static char* g_b64 = nullptr;                    // buffer do áudio em base64 (PSRAM)
#define AUDIO_CHUNK_SAMPLES 8000                 // 0,5 s por mensagem
#define B64_BUF_BYTES (AUDIO_CHUNK_SAMPLES * 2 / 3 * 4 + 256)

// O usuário pediu uma informação (pergunta ou pedido de busca)? Se só contou algo sobre ele, não pesquisa.
static bool pede_info(const String& said) {
  String l = " " + said + " "; l.toLowerCase();
  if (l.indexOf('?') >= 0) return true;
  static const char* const P[] = {" qual ", " quais ", " quando ", " quem ", " como ", " onde ", " quanto", " por que ", " porque ",
                                  " o que ", " pesquisa", " procura", " busca", " me fala", " me diz", " me conta", " notícia",
                                  " noticia", " resultado", " preço", " preco", " lançamento", " lancamento", " lança ", " saiu ",
                                  " vai sair", " previsão", " placar", " cotação", " sabe se", " será que", " sera que"};
  for (auto p : P) if (l.indexOf(p) >= 0) return true;
  return false;
}
// A Voyager pediu algo ao usuário (pergunta ou "repete")? Então o microfone abre de novo, sem wake word.
// Vale também quando a pergunta não é a última frase: "Diferença entre o quê? Preciso saber para responder."
static bool asks_user(const String& said) {
  String t = said; t.trim();
  String l = t; l.toLowerCase();
  static const char* const PEDE[] = {"pode repetir", "poderia repetir", "repete", "repita", "o que você quis dizer",
                                     "o que quis dizer", "preciso saber", "me diga", "me fala qual", "qual deles",
                                     "não entendi o que", "pode falar de novo", "fale de novo"};
  for (auto p : PEDE) if (l.indexOf(p) >= 0) return true;
  int q = t.lastIndexOf('?');
  if (q < 0) return false;
  String tail = t.substring(q + 1); tail.trim();
  if (tail.length() <= 3) return true;           // terminou com a pergunta
  int frases = 0;                                // depois da pergunta: no máximo uma frase curta de explicação
  for (unsigned i = 0; i < tail.length(); i++) if (tail[i] == '.' || tail[i] == '!') frases++;
  return tail.length() < 160 && frases <= 1;
}
static String live_audio_instruction() {
  String s = live_base_instruction();
  if (wx.ok && wx.ndays > 0) s += forecast_list(7) + " ";   // 7 dias (16 deixava o prompt enorme e a resposta mais lenta)
  s += String("Para hora, data, ano e clima de ") + g_city + " responda NA HORA, em uma frase curta, só com os dados acima, sem pesquisar, sem função e sem inventar; "
       "para notícias, outras cidades ou fatos atuais chame a função pesquisar_internet; o resto responda direto, sem pesquisar. "
       "O usuário fala por voz em português do Brasil. Se a fala estiver cortada, incompleta ou sem sentido "
       "(ex.: só \"gostaria que você\"), NÃO invente um assunto: peça para ele repetir, em uma pergunta curta. "
       "Se o áudio for só ruído, música, TV ou outras pessoas conversando entre si (sem falar com você), "
       "responda apenas \"Não entendi.\" e nada mais. "
       "Se pedirem notícias, cite duas ou três manchetes concretas; nesse caso pode usar até quatro frases. ";
  if (g_hist_n > 0) {
    s += "Conversa até agora (continue a partir dela): ";
    for (int i = 0; i < g_hist_n; i++) s += "Usuário: " + g_hist_user[i] + " | Voyager: " + g_hist_model[i] + " || ";
  }
  return s;
}

static String live_audio_setup_json(const String& instruction) {
  JsonDocument d(&g_psram_alloc);
  d["setup"]["model"] = String("models/") + LIVE_MODELS[0];
  d["setup"]["generationConfig"]["responseModalities"][0] = "AUDIO";
  d["setup"]["generationConfig"]["speechConfig"]["voiceConfig"]["prebuiltVoiceConfig"]["voiceName"] = LIVE_VOICE;
  if (g_think_cfg) {
    d["setup"]["generationConfig"]["thinkingConfig"]["thinkingBudget"] = 0;
    d["setup"]["generationConfig"]["thinkingConfig"]["includeThoughts"] = false;
  }
  d["setup"]["systemInstruction"]["parts"][0]["text"] = instruction;
  d["setup"]["realtimeInputConfig"]["automaticActivityDetection"]["disabled"] = true;   // o S3 diz onde começa e termina a fala
  JsonObject itr = d["setup"]["inputAudioTranscription"].to<JsonObject>();
  if (lang_cfg_on()) itr["languageCodes"][0] = "pt-BR";   // transcreve só em português (não sai turco/francês com música)
  d["setup"]["outputAudioTranscription"].to<JsonObject>();
  add_live_tools(d, false);                      // sem Pesquisa Google direta: responde mais rápido (pesquisa só via função)
  String out;
  serializeJson(d, out);
  return out;
}

static void pre_connect_task(void*) {
  bool ok = false;
  String setup;
  if (g_bg_net) {                                // clima/agenda baixando: espera acabar (duas conexões seguras = pouca RAM)
    uint32_t w0 = millis();
    while (g_bg_net && millis() - w0 < 6000) delay(20);
    Serial.printf("[Live] Esperou %u ms a conexão do clima/agenda terminar.\n", (unsigned)(millis() - w0));
  }
  for (int tent = 0; tent < 3 && !ok; tent++) {  // 3 tentativas (Wi-Fi fraco ou RAM ocupada por outra conexão)
  if (tent) delay(700);
  if (!ensure_wifi()) { Serial.println("[Live] Sem Wi-Fi para conectar."); continue; }
  if (!setup.length()) setup = live_audio_setup_json(live_audio_instruction());
  bool con = g_pre_ws.connect(LIVE_HOST, String(LIVE_PATH) + GEMINI_API_KEY);
  if (!con) {
    Serial.printf("[Live] Falha ao abrir a conexão (tentativa %d; RAM interna livre %u, maior bloco %u).\n", tent + 1,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    g_pre_ws.c.stop();
    continue;
  }
  {
    if (g_pre_ws.send_text(setup)) {
      size_t len = 0; bool ovf = false;
      unsigned long ts = millis();
      while (millis() - ts < LIVE_SETUP_TIMEOUT_MS) {
        int op = g_pre_ws.read_message(json_buffer, JSON_BUF_BYTES, len, ovf, LIVE_SETUP_TIMEOUT_MS);
        if (op == 8 || op < 0) break;
        json_buffer[len] = 0;
        if (strstr((const char*)json_buffer, "setupComplete")) { ok = true; break; }
      }
      if (!ok) {
        Serial.printf("[Live] Setup (áudio) não aceito (código %u: %s)\n", g_pre_ws.close_code, g_pre_ws.close_reason.c_str());
        String cr = g_pre_ws.close_reason; cr.toLowerCase();
        if (g_lang_cfg == 1 && (cr.indexOf("language") >= 0 || !g_think_cfg)) lang_cfg_off();   // recusou o languageCodes
        else g_think_cfg = false;                // na próxima tenta sem thinkingConfig
        g_pre_ws.c.stop();
        setup = "";
      }
    }
  }
  }
  g_pre_ready_ms = millis() - g_pre_t0;
  g_pre_state = ok ? 2 : -1;
  vTaskDelete(nullptr);
}

// Começa a conectar em segundo plano (chamar logo antes de gravar o comando).
static bool live_pre_start() {
  if (!g_b64) g_b64 = (char*)ps_malloc(B64_BUF_BYTES);
  if (!g_b64) return false;
  g_pre_state = 1;
  g_pre_t0 = millis();
  if (xTaskCreatePinnedToCore(pre_connect_task, "live_pre", 14336, nullptr, 1, nullptr, 0) != pdPASS) { g_pre_state = 0; return false; }
  return true;
}

static bool live_pre_wait() {
  unsigned long t = millis();
  while (g_pre_state == 1 && millis() - t < LIVE_SETUP_TIMEOUT_MS + 2000) delay(10);
  return g_pre_state == 2;
}

static void live_pre_abort() {
  if (live_pre_wait()) g_pre_ws.close();
  g_pre_state = 0;
}

static bool ws_send_raw_text(const char* a, const char* b, size_t bl, const char* c) {
  // monta "a + b + c" num único frame de texto (b = base64 já pronto)
  size_t al = strlen(a), cl = strlen(c);
  static char* frame = nullptr;
  if (!frame) frame = (char*)ps_malloc(B64_BUF_BYTES + 256);
  if (!frame || al + bl + cl > B64_BUF_BYTES + 256) return false;
  memcpy(frame, a, al); memcpy(frame + al, b, bl); memcpy(frame + al + bl, c, cl);
  return g_pre_ws.send_frame(0x1, (const uint8_t*)frame, al + bl + cl);
}

// ---- Envio da fala ao Gemini ENQUANTO você fala (economiza o tempo de envio no fim) ----
static volatile int g_stream_state = 0;          // 0 parado, 1 enviando, 2 terminou (enviou), 3 terminou sem enviar, -1 erro
static volatile size_t g_stream_sent = 0;        // amostras já enviadas
static float g_hp_px = 0, g_hp_py = 0;           // filtro passa-altas contínuo entre pedaços
static int32_t g_hp_peak = 1;

static void stream_reset_dsp() { g_hp_px = 0; g_hp_py = 0; g_hp_peak = 1; }

// Mesmo tratamento do normalize_audio (passa-altas + ganho), mas pedaço a pedaço, sem mexer em mic_buffer.
static void stream_process(const int16_t* in, int16_t* out, size_t k) {
  for (size_t i = 0; i < k; i++) {
    float x = in[i];
    float y = 0.97f * (g_hp_py + x - g_hp_px);
    g_hp_px = x; g_hp_py = y;
    int32_t v = (int32_t)y;
    int32_t a = v < 0 ? -v : v;
    if (a > g_hp_peak) g_hp_peak = a;
    out[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
  }
  float g = (float)NORM_TARGET / (float)g_hp_peak;
  if (g > NORM_MAX_GAIN) g = NORM_MAX_GAIN;
  if (g <= 1.05f) return;
  for (size_t i = 0; i < k; i++) {
    int32_t v = (int32_t)(out[i] * g);
    out[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
  }
}

static bool stream_send_chunk(size_t off, size_t k) {
  static int16_t* tmp = nullptr;
  if (!tmp) tmp = (int16_t*)ps_malloc(AUDIO_CHUNK_SAMPLES * 2);
  if (!tmp) return false;
  stream_process(mic_buffer + off, tmp, k);
  size_t olen = 0;
  if (mbedtls_base64_encode((unsigned char*)g_b64, B64_BUF_BYTES, &olen, (const unsigned char*)tmp, k * 2) != 0) return false;
  return ws_send_raw_text("{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"", g_b64, olen, "\"}}}");
}

static void audio_stream_task(void*) {
  bool started = false, ok = true;
  for (;;) {
    if (g_pre_state == -1 || g_pre_state == 0) break;          // conexão falhou/cancelada
    if (g_pre_state == 2 && g_rec_speaking) {
      if (!started) { ok = g_pre_ws.send_text("{\"realtimeInput\":{\"activityStart\":{}}}"); started = true; }
      while (ok && g_rec_got - g_stream_sent >= AUDIO_CHUNK_SAMPLES) {
        ok = stream_send_chunk(g_stream_sent, AUDIO_CHUNK_SAMPLES);
        if (ok) g_stream_sent += AUDIO_CHUNK_SAMPLES;
      }
      if (!ok) break;
    }
    if (g_rec_done) break;
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  g_stream_state = !ok ? -1 : (started ? 2 : 3);
  vTaskDelete(nullptr);
}

// Chamar logo depois de live_pre_start(), antes de gravar.
static void audio_stream_start() {
  g_rec_got = 0; g_rec_speaking = false; g_rec_done = false;
  g_stream_sent = 0;
  stream_reset_dsp();
  g_stream_state = 1;
  if (xTaskCreatePinnedToCore(audio_stream_task, "voz_envio", 6144, nullptr, 2, nullptr, 0) != pdPASS) g_stream_state = 3;
}
static void audio_stream_stop() {                // fim da gravação: espera a tarefa terminar
  g_rec_done = true;
  unsigned long t = millis();
  while (g_stream_state == 1 && millis() - t < 6000) delay(5);
}

// Manda a fala gravada e toca a resposta. true = respondeu em voz (comando_out = o que o Gemini ouviu).
static bool live_audio_turn(size_t rec_bytes, String& comando_out) {
  unsigned long t0 = millis();
  g_live_conn_ok = false;
  if (!live_pre_wait()) { g_pre_state = 0; Serial.println("[Live] Conexão antecipada falhou; usando o Groq."); return false; }
  g_live_conn_ok = true;
  unsigned long t_wait = millis() - t0;
  size_t n = rec_bytes / 2;
  audio_stream_stop();                           // (já parou ao fim da gravação; garante)
  bool ok = true;
  size_t off = 0;
  if (g_stream_state == -1) ok = false;
  else if (g_stream_state == 2) off = g_stream_sent;   // boa parte já foi enquanto você falava
  else { stream_reset_dsp(); ok = g_pre_ws.send_text("{\"realtimeInput\":{\"activityStart\":{}}}"); }
  size_t ja = off;
  for (; ok && off < n; off += AUDIO_CHUNK_SAMPLES) {    // manda só o que falta
    size_t k = n - off; if (k > AUDIO_CHUNK_SAMPLES) k = AUDIO_CHUNK_SAMPLES;
    ok = stream_send_chunk(off, k);
  }
  if (ok) ok = g_pre_ws.send_text("{\"realtimeInput\":{\"activityEnd\":{}}}");
  if (ja && LOG_DETALHADO) Serial.printf("[Live] %.1f s da fala já tinham ido enquanto você falava.\n", (float)ja / SAMPLE_RATE);
  unsigned long t_sent = millis() - t0;
  if (!ok) { Serial.println("[Live] Falha ao enviar o áudio; usando o Groq."); g_pre_ws.c.stop(); g_pre_state = 0; return false; }

  if (LOG_DETALHADO) Serial.printf("[Live] %s (voz direta)\n", LIVE_MODELS[0]);
  LiveResult r;
  stx = Streamer();
  unsigned long t_first = 0;
  g_first_audio_ms = 0;
  live_receive(g_pre_ws, r, false, true, t0, t_first);   // limite curto: ruído não deixa a tela presa em "pensando"
  ws_idle_hook = nullptr;
  g_pre_ws.close();
  g_pre_state = 0;

  r.heard.trim();
  r.said.trim();
  comando_out = r.ruido ? String("[ruído]") : r.heard;   // ruído: o loop volta calado (sem tentar pelo Groq)
  if (r.ruido) {                                 // "Gostaria de saber qual." + "Não entendi": frase cortada no meio, não ruído
    String h = r.heard; h.toLowerCase();
    for (const char* m : {"<noise>", "[noise]", "?noise?", "(noise)", "noise"}) h.replace(m, " ");
    h.trim();
    String sd = r.said; sd.toLowerCase();
    int pal = 0; for (unsigned i = 0; i < h.length(); i++) if (h[i] == ' ') pal++;
    if (sd.startsWith("não entendi") && pal >= 2 && !is_hallucination(h)) {
      comando_out = "[cortado]";
      hist_add(r.heard, "(o usuário parou no meio da frase; a continuação vem a seguir: junte as duas partes)");
    }
  }
  if (r.heard.length()) Serial.printf("[S3] Comando: \"%s\"\n", r.heard.c_str());
  if (r.said.length()) Serial.printf("%s: %s\n", ASSISTANT_NAME, r.said.c_str());
  if (LOG_DETALHADO) Serial.printf("[LAT] conexão levou %lu ms | esperou mais %lu ms | envio do áudio=%lu ms | 1º áudio=%lu ms após o fim da fala | Wi-Fi %d dBm\n",
                  g_pre_ready_ms, t_wait, t_sent, t_first, (int)WiFi.RSSI());

  bool played = false;
  if (g_search_q.length()) {                     // vai pesquisar: o loop responde pela sessão com Google
    if (r.streamed) stream_finish();
    g_last_said = "";
    return true;
  }
  if (r.streamed) { preferred_live = 0; stream_finish(); played = true; }   // já tocou: não repete pelo Groq
  else if (r.pcm_len >= 2000 && !r.ruido) { preferred_live = 0; played = send_audio_to_wroom(out_buffer, r.pcm_len & ~(size_t)1, r.rate); }
  if (!played) return false;

  g_last_said = r.said;
  hist_add(r.heard.length() ? r.heard : String("(fala do usuário)"), g_last_said);
  if (r.server_cut && g_last_said.length() > 0) {      // servidor cortou no meio: pede para continuar
    Serial.println("[Live] Resposta cortada pelo servidor; continuando de onde parou...");
    LiveResult r2;
    g_tools_off = true;                          // a continuação não pode chamar a pesquisa de novo
    bool okc = live_speak("Continue exatamente de onde você parou, sem repetir o que já disse e sem introdução.", true, false, true, r2);
    g_tools_off = false;
    g_search_q = "";
    if (okc) {
      String resto = r2.said; resto.trim();
      g_last_said += " " + resto;
      if (g_hist_n > 0) g_hist_model[g_hist_n - 1] = g_last_said;
    }
  }
  return true;
}


// ------------------------------ SETUP --------------------------------
void halt_msg(const char* msg) {
  while (true) { Serial.println(msg); delay(2000); }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n[S3] Iniciando assistente Voyager " FW_VERSION " (mais rápido: fim da fala 0,65 s, prompt menor; e-mail só se pedir)...");

  Serial.printf("[S3] Motivo do último reinício: %s (%d)\n", reset_motivo(), (int)esp_reset_reason());
  // Blocos de 4 KB ou mais pedidos com malloc (buffers da conexão segura, textos grandes) vão para a PSRAM:
  // a RAM interna fica para o Wi-Fi, as tarefas e o modelo da wake word.
  heap_caps_malloc_extmem_enable(4096);
  { void* t = malloc(8192); if (LOG_DETALHADO) Serial.printf("[MEM] malloc grande vai para: %s\n", t && esp_ptr_external_ram(t) ? "PSRAM" : "RAM interna"); free(t); }
  mem_report("no boot:");
  if (!psramFound()) halt_msg("[S3] ERRO: PSRAM não encontrada. Verifique memory_type = qio_opi e BOARD_HAS_PSRAM.");
  cfg_load();                                    // volumes, tema e cidade salvos
  display_set_settings(g_vv, g_mv, g_tema, g_city.c_str());
  display_init();                                // tela liga logo no começo (estado: repouso)
  mic_buffer  = (int16_t*)ps_malloc(AUDIO_BYTES_MAX);
  stt_body    = (uint8_t*)ps_malloc(STT_BODY_MAX);
  out_buffer  = (uint8_t*)ps_malloc(OUT_MAX_BYTES);
  json_buffer = (uint8_t*)ps_malloc(JSON_BUF_BYTES + 1);
  if (!mic_buffer || !stt_body || !out_buffer || !json_buffer) halt_msg("[S3] ERRO: sem memória na PSRAM.");

  Serial1.setRxBufferSize(1024);
  Serial1.begin(LINK_BAUD, SERIAL_8N1, LINK_RX, LINK_TX);

  WiFi.mode(WIFI_STA);
  // Brasil: libera os canais 1 a 13 (o padrão do ESP32 só enxerga até o 11; hotspots no canal 13 não apareciam)
  wifi_country_t br = {"BR", 1, 13, 20, WIFI_COUNTRY_POLICY_MANUAL};
  esp_wifi_set_country(&br);
  WiFi.setTxPower(WIFI_POWER_17dBm);             // mais alcance no envio da voz (19,5 só com capacitor na alimentação: brownout)
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  wifi_saved_load();                             // redes salvas pela tela de Wi-Fi
  ensure_wifi();                                 // busca o ponto mais forte da malha; se falhar, tenta de novo quando precisar

  configTzTime(TZ_INFO, "pool.ntp.org", "a.st1.ntp.br", "time.google.com");   // sincroniza em segundo plano

  setup_i2s();
#if USE_LOCAL_WAKE
  g_local_wake = wake_init(WAKE_SOFT_CUTOFF, LOCAL_WAKE_WINDOW);
  if (!g_local_wake) Serial.println("[S3] ERRO: wake word local indisponível.");
#endif
  cfg_send_volumes();                            // volumes salvos -> WROOM
  wroom_command("MRESUME");                      // se o S3 reiniciou no meio de uma resposta, a música não fica presa em pausa
  g_wx_mtx = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(weather_task, "clima", 20480, nullptr, 1, nullptr, 0);   // 20 KB: agora faz 2 conexões HTTPS seguidas (Open-Meteo + METAR)
  xTaskCreatePinnedToCore(mem_task, "memoria", 3072, nullptr, 1, nullptr, 0);   // [MEM] a cada 30 s
  Serial.printf("[S3] Pronto em %lu ms. Diga \"%s\".\n\n", millis(), WAKE_WORD);
  wroom_command("BEEP");                         // avisa que já pode chamar
}

// ------------------------------- LOOP --------------------------------
void falha() { wroom_command("ERR"); }


// Procura "voyager" (ou variação) no começo da transcrição; devolve o comando sem ela, ou "" se não achou.
static bool split_wake(const String& txt, String& comando) {
  String t = txt; t.toLowerCase();
  int idx = -1, skip = 0;
  for (size_t i = 0; i < sizeof(WAKE_VARIANTS) / sizeof(WAKE_VARIANTS[0]) && idx < 0; i++) {
    idx = t.indexOf(WAKE_VARIANTS[i]);
    skip = strlen(WAKE_VARIANTS[i]);
  }
  if (idx < 0 || idx > 25) return false;              // tem que estar no começo ("ei voyager, ...")
  int end = idx + skip;
  while (end < (int)txt.length() && isalpha((unsigned char)txt[end])) end++;   // resto da palavra ("voyager" -> inteira)
  comando = strip_leading(txt.substring(end));
  return true;
}


// Escuta contínua 100% local: o áudio só alimenta o modelo do S3 e é descartado.
// Retorna true quando a wake word é detectada.
bool listen_local_wake() {
  static int32_t raw[160];                       // 10 ms de áudio
  static int16_t pcm[160];
  static unsigned long last_log = 0;
  int32_t fpk = 0;
  float prob = 0;
  static bool pend = false;                      // já cruzou o corte: ouve mais WAKE_CONFIRM_MS e mede o pico (diagnóstico)
  static unsigned long t_hit = 0;
  static float p_hit = 0, p_max = 0;
  static unsigned long rej_until = 0;            // depois de recusar um disparo, ignora novos por um instante
  pend = false;
  for (;;) {
    size_t bytes = 0;
    if (i2s_read(I2S_PORT, raw, sizeof(raw), &bytes, pdMS_TO_TICKS(500)) != ESP_OK || bytes == 0) return false;
    size_t n = bytes / 4;
    for (size_t i = 0; i < n; i++) {
      int32_t s = raw[i] >> g_wshift;
      int32_t as = s < 0 ? -s : s;
      if (as > fpk) fpk = as;
      pcm[i] = (int16_t)(s > 32767 ? 32767 : (s < -32768 ? -32768 : s));
    }
    {                                            // ganho automático: música alta estourava o sinal e a wake word não via nada
      static int frames = 0, clips = 0;
      static int32_t win_pk = 0;
      frames++;
      if (fpk >= 30000) clips++;
      if (fpk > win_pk) win_pk = fpk;
      if (frames >= 50) {                        // a cada 0,5 s
        if (clips >= 3 && g_wshift < 16) { g_wshift++; if (LOG_DETALHADO) Serial.printf("[WAKE] som alto: ganho do microfone menor (shift %d)\n", g_wshift); }
        else if (win_pk < 7000 && g_wshift > WAKE_SHIFT) {
          static int quiet = 0;
          if (++quiet >= 6) { quiet = 0; g_wshift--; if (LOG_DETALHADO) Serial.printf("[WAKE] ambiente calmo: ganho do microfone volta (shift %d)\n", g_wshift); }
        }
        frames = clips = 0; win_pk = 0;
      }
    }
    fpk = 0;
    {                                            // enquanto escuta: música do WROOM -> tela, e Wi-Fi na malha
      static unsigned long last_idle = 0;
      if (millis() - last_idle > 100) {
        last_idle = millis();
        wroom_poll_meta();
        touch_music_poll();                      // botões da tela Música
        if (display_wifi_open() || display_mic_muted()) return false;   // abriu uma tela / desligou o mic: sai da escuta
        wifi_maintain();
      }
    }
    static unsigned long last_near = 0;
    bool hit = wake_process(pcm, n, &prob);
    if (pend) {                                  // continua ouvindo um pouco depois do disparo: o pico separa "Voyager" de falso
      if (prob > p_max) p_max = prob;
      if (millis() - t_hit >= WAKE_CONFIRM_MS) {
        pend = false;
        char hb[96]; wake_history(hb, sizeof(hb));
        bool ok = p_max >= ((g_mu.conn && g_mu.playing) ? WAKE_CONFIRM_MUSICA : WAKE_CONFIRM_MIN);
        if (LOG_DETALHADO || !ok) Serial.printf("[WAKE] %s: pico %.2f nos %d ms seguintes (disparou com %.2f, precisa %.2f) | forma: %s| shift %d | música %d\n",
                      ok ? "confirmada" : "RECUSADA (pico baixo, provável falso)", p_max, WAKE_CONFIRM_MS, p_hit, WAKE_CONFIRM_MIN,
                      hb, g_wshift, (int)(g_mu.conn && g_mu.playing));
        if (!ok) { rej_until = millis() + 600; continue; }   // falso: não bipa, segue ouvindo
        g_wake_prob = p_hit;
        return true;
      }
      continue;
    }
    {                                            // com música: um "quase" abaixa a música na hora (o resto da palavra passa)
      static unsigned long last_duck = 0;
      if (!hit && prob >= 0.15f && g_mu.conn && g_mu.playing && millis() - last_duck > 4000) {
        last_duck = millis();
        wroom_send_nowait("MDUCK");             // sem esperar o WROOM: a escuta não perde áudio
        if (LOG_DETALHADO) Serial.printf("[WAKE] talvez \"Voyager\" (prob=%.2f): música abaixada por 3 s\n", prob);
      }
    }
    if (!hit && prob >= 0.20f && prob < WAKE_SOFT_CUTOFF && millis() - last_near > 1500) {   // quase: ajuda a calibrar
      last_near = millis();
      if (LOG_DETALHADO) Serial.printf("[WAKE] quase (prob=%.2f, precisa %.2f)\n", prob, WAKE_SOFT_CUTOFF);
    }
    if (hit && millis() < rej_until) hit = false;   // logo depois de um falso recusado
    if (hit) {
      Serial.printf("[WAKE] \"%s\" detectada localmente (prob=%.2f)\n", ASSISTANT_NAME, prob);
      pend = true; t_hit = millis(); p_hit = p_max = prob;
      continue;
    }
    if (millis() - last_log > 10000) {           // a cada 10 s mostra o maior valor visto (diagnóstico)
      last_log = millis();
      if (LOG_DETALHADO) Serial.printf("[WAKE] escutando... maior prob. nos últimos 10 s = %.2f\n", wake_peak());
    }
  }
}

void loop() {
  size_t rec_bytes = 0;

  if (g_local_wake) {                            // ===== wake word local =====
    if (g_ui_busy) music_after_turn();           // acabou de atender: pedido de música / volta a tocar
    g_ui_busy = false;                           // em repouso: o clima pode atualizar em segundo plano
    wroom_poll_meta();                           // música do celular (Bluetooth) -> tela
    touch_music_poll();                          // botões da tela Música
    wifi_ui_poll();                              // tela de Wi-Fi (busca / conexão)
    if (display_wifi_open()) { delay(20); return; }   // tela de Wi-Fi/Config/Mic aberta: wake word pausada
    if (display_mic_muted()) { wifi_maintain(); delay(20); return; }   // microfone desligado: não escuta nada
    wifi_maintain();                             // mantém no ponto de acesso mais forte da malha
    if (!listen_local_wake()) { delay(50); return; }
    wifi_scan_abort();                           // ouviu "Voyager": rádio livre para a resposta
    bool com_musica = g_mu.conn && (g_mu.playing || millis() - g_mu_play_at < 4000);   // tocando ou acabou de mudar
    if (com_musica && g_wake_prob < WAKE_CUTOFF_MUSICA) {   // com música, chamada fraca dispararia demais
      Serial.printf("[WAKE] Com música, prob %.2f abaixo de %.2f; ignorado.\n", g_wake_prob, WAKE_CUTOFF_MUSICA);
      wake_reset();
      return;
    }
    g_ui_busy = true;
    display_set_state(UI_LISTEN);               // a tela reage NA HORA
    bool fraca = g_wake_prob < LOCAL_WAKE_CUTOFF;   // de longe/de costas: aceita, mas o comando tem que ser fala de verdade
    g_min_voice_ms = fraca ? SOFT_MIN_VOICE_MS : VAD_MIN_VOICE_MS;
    if (fraca && LOG_DETALHADO) Serial.printf("[WAKE] Chamada fraca (prob %.2f, longe?): aceita; precisa falar o comando.\n", g_wake_prob);
    if (g_mu.conn) {                             // música para NA HORA (o WROOM só pausa se estiver tocando)
      wroom_command("MHOLD");
      g_mu_resume = true;                        // volta sozinha ao terminar (ou se for falso disparo)
    }
    if (LOG_DETALHADO) Serial.printf("[WAKE] música=%d, bipa na hora\n", (int)com_musica);
    hist_clear();
    bool conversa = false;                       // true = respondendo a uma pergunta do Voyager (sem wake word)
    int voltas = 0;
    bool reouvir = false;                       // já deu uma 2ª chance depois de ruído
    for (;;) {
      g_talk_at = millis();
      if (conversa) g_min_voice_ms = VAD_MIN_VOICE_MS;   // resposta curta ("sim" = 0,4 s) vale, mesmo se a chamada foi fraca
      display_set_state(UI_LISTEN);
      g_tool_res_turno = "";
      bool pre = USE_LIVE_AUDIO && live_pre_start();   // já vai conectando ao Gemini enquanto o usuário fala
      if (pre) audio_stream_start();             // e manda a fala enquanto ela acontece
      if (!conversa) { wroom_command("BEEP"); delay(60); }   // na conversa não bipa: segue natural
      int rc = record_command(rec_bytes, conversa ? CONVERSA_ESPERA_MS : VAD_START_TIMEOUT_MS);
      if (pre) audio_stream_stop();
      if (rc <= 0 && pre) live_pre_abort();
      if (rc < 0) { falha(); break; }
      if (rc == 0) { if (conversa) Serial.println("[S3] Sem resposta; voltando a esperar a wake word."); break; }
      display_set_state(UI_THINK);
      if (pre) {                                 // voz direto ao Gemini Live
        g_last_said = "";
        String ouvido;
        if (live_audio_turn(rec_bytes, ouvido)) {
          {                                      // ouviu ruído/música ("." ou "[noise]") mas a IA quis pesquisar: ignora, calada
            String h = ouvido; h.trim(); h.toLowerCase();
            bool letras = false;
            for (unsigned i = 0; i < h.length() && !letras; i++) letras = isalpha((uint8_t)h[i]) || (uint8_t)h[i] >= 0xC3;
            if (g_search_q.length() && (h.length() < 4 || !letras || h.indexOf("noise") >= 0 || h.startsWith("[") || is_hallucination(ouvido))) {
              Serial.printf("[S3] Pesquisa \"%s\" ignorada: o que ela ouviu (\"%s\") não é um pedido.\n", g_search_q.c_str(), ouvido.c_str());
              g_search_q = "";
              srch_abort();
              break;
            }
          }
          if (g_search_q.length() && !pede_info(ouvido)) {   // ele só comentou algo ("tenho o GTA 6"): conversa, sem pesquisar
            Serial.printf("[S3] Pesquisa \"%s\" ignorada: \"%s\" é um comentário, não um pedido. Respondendo sem pesquisar.\n",
                          g_search_q.c_str(), ouvido.c_str());
            g_search_q = "";
            srch_abort();
            LiveResult rc;
            if (!live_speak(ouvido, true, false, true, rc)) Serial.println("[Live] Resposta ao comentário falhou.");
          }
          if (g_search_q.length()) {             // pediu algo da internet: responde com a Pesquisa Google do Live
            String q = g_search_q;
            g_search_q = "";
            LiveResult rs;
            unsigned long ts0 = millis();
            if (srch_answer(q)) { /* respondeu pela sessão com Google, aberta assim que a IA pediu a pesquisa */ }
            else if (!live_speak(q, true, true, true, rs)) Serial.println("[Live] Pesquisa falhou.");
            else Serial.printf("[LAT] pesquisa respondida em %lu ms\n", millis() - ts0);
          }
          delay(250);                            // deixa o eco do alto-falante acabar (era 400)
          String o = ouvido; o.toLowerCase();
          for (const char* m : {"<noise>", "[noise]", "?noise?", "(noise)", "noise"}) o.replace(m, " ");
          o.trim();
          // Ela respondeu algo de verdade (ex.: "Sim. <noise>" -> remarcou e avisou): não é ruído, segue a conversa normal.
          bool ruido = g_last_said.length() == 0 && (o.length() < 2 || o.startsWith("[") || is_hallucination(o));
          if (ruido) {
            if (conversa && !reouvir) {            // ela tinha perguntado algo: dá mais uma chance (sem bipe)
              reouvir = true;
              Serial.println("[S3] Não entendi a resposta (ruído); ouvindo de novo...");
              continue;
            }
            Serial.println("[S3] O Gemini só ouviu ruído; não continua a conversa.");
            break;
          }
          reouvir = false;
          if (++voltas >= 3) break;              // no máximo 3 trocas seguidas sem a wake word
          if (!asks_user(g_last_said)) break;    // não pediu nada ao usuário
          conversa = true;
          Serial.printf("[S3] Conversa: aguardando sua resposta (até %d s)...\n", CONVERSA_ESPERA_MS / 1000);
          continue;
        }
        // falhou antes de tocar algo
        String o2 = ouvido;
        for (const char* m : {"<noise>", "[noise]", "?noise?", "(noise)"}) o2.replace(m, " ");   // "Sim. <noise>" = "Sim."
        o2.trim();
        String o3 = o2; o3.toLowerCase();
        if (o2 == "[cortado]") {                 // frase incompleta: ouve a continuação sem bipe
          if (!reouvir) {
            reouvir = true; conversa = true;
            Serial.println("[S3] Frase parece incompleta; ouvindo a continuação...");
            continue;
          }
          Serial.println("[S3] Frase incompleta de novo; voltando ao normal.");
          break;
        }
        if (!g_live_conn_ok) Serial.println("[S3] Sem conexão com o Gemini Live; tentando pelo Groq com a mesma fala.");
        else if (o2.length() == 0) Serial.println("[S3] O Gemini não respondeu nem transcreveu; tentando pelo Groq com a mesma fala.");
        else if (o2.length() < 3 || o3.indexOf("noise") >= 0 || o2.startsWith("[") || is_hallucination(o2)) {   // não ouviu nada de útil: volta na hora, sem erro
          if (conversa && !reouvir) {            // ela estava esperando uma resposta (ex.: o "sim"): ouve mais uma vez
            reouvir = true;
            Serial.println("[S3] Não entendi a resposta (ruído); ouvindo de novo...");
            continue;
          }
          Serial.println("[S3] O Gemini não ouviu um comando; voltando ao normal.");
          break;
        }
        if (g_tool_res_turno.length()) {         // a agenda JÁ respondeu; só a voz falhou: fala o resultado (não pede de novo)
          String t = g_tool_res_turno;
          int k = t.indexOf(" (Ainda NÃO"); if (k > 0) t = t.substring(0, k);
          k = t.indexOf(" (até "); if (k > 0) { int e = t.indexOf(')', k); if (e > 0) t.remove(k, e - k + 1); }
          t.replace(" -> ", " para "); t.replace("Pergunte se confirma.", "Confirma?"); t.replace("Pergunte se confirma apagar.", "Confirma?");
          if (t.startsWith("ERRO")) t = "A agenda não respondeu agora. Tenta de novo em instantes.";
          Serial.printf("[S3] Voz falhou depois da agenda; falo o resultado: %s\n", t.c_str());
          LiveResult rt;
          live_speak(t, false, false, true, rt);
          g_last_said = t;
          hist_add(o2, t);
          delay(400);
          if (!asks_user(t)) break;
          conversa = true;
          continue;
        }
        g_pre_cmd = o2;                          // ouviu, mas não respondeu: usa o texto (sem passar pelo Groq)
      }
      unsigned long t0 = millis();
      g_stt_prompt = nullptr;                      // sem dica: o Whisper às vezes "inventa" a dica em ruído
      String comando = g_pre_cmd.length() ? g_pre_cmd : transcribe_with_groq(rec_bytes);
      g_pre_cmd = "";
      g_stt_prompt = nullptr;
      unsigned long t_stt = millis() - t0;
      comando.trim();
      { String resto; if (split_wake(comando, resto)) comando = resto; }   // se repetiu "Voyager" no comando, tira
      Serial.printf("[S3] Comando: \"%s\"\n", comando.c_str());
      if (is_weather_question(comando)) g_show_wx_after = true;
      if (comando.length() == 0 || is_hallucination(comando)) { Serial.println("[S3] Comando vazio ou ruído; voltando."); break; }
      unsigned long t1 = millis();
      g_first_audio_ms = 0;
      g_last_said = "";
      String local = local_answer(comando);
      bool ok;
      if (local.length() > 0) { if (LOG_DETALHADO) Serial.printf("[S3] Resposta local: %s\n", local.c_str()); ok = answer_question(comando, local); }
      else ok = answer_question(comando);
      if (LOG_DETALHADO) Serial.printf("[LAT] STT=%lu ms | até começar a falar=%lu ms | total=%lu ms (%s)\n", t_stt,
                    g_first_audio_ms > t1 ? g_first_audio_ms - t1 : 0, millis() - t1, local.length() ? "local" : "nuvem");
      if (!ok) { Serial.println("[S3] Falha ao responder."); falha(); break; }
      delay(250);                                // deixa o eco do alto-falante acabar (era 400)
      // O Voyager terminou com uma pergunta? Então escuta a resposta sem precisar da wake word.
      if (!asks_user(g_last_said)) break;      // não pediu nada ao usuário
      conversa = true;
      Serial.printf("[S3] Conversa: aguardando sua resposta (até %d s)...\n", CONVERSA_ESPERA_MS / 1000);
    }
    hist_clear();
    g_min_voice_ms = VAD_MIN_VOICE_MS;
    display_set_state(UI_IDLE);
    wake_reset();                                // não reagir à própria voz que acabou de tocar
    return;
  }

  // Sem o modelo local da wake word não há como escutar: avisa e tenta de novo.
  static unsigned long last_warn = 0;
  if (millis() - last_warn > 10000) { last_warn = millis(); Serial.println("[S3] ERRO: modelo da wake word não carregou; reinicie a placa."); }
  delay(500);
}
