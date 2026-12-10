// =====================================================================
//  Tela do Voyager — 2,8" 320x240 (SPI) com LovyanGFX. TFT_DRIVER: 1 = ST7789 (tela touch TPM408), 0 = ILI9341 (antiga)
//  Ligação: CS=15  RESET=4  DC=16  MOSI=13  SCK=14  MISO=21  LED=3V3
//  Touch XPT2046 (SPI3 próprio): T_CLK=7  T_CS=5  T_DIN=8  T_DO=9  T_IRQ=6
//  Desenha num sprite de 320x240 (16 bits, 150 KB na PSRAM) e envia a tela inteira.
//  Roda numa tarefa no núcleo 0 com prioridade baixa: se faltar tempo, pula quadro,
//  nunca atrasa o microfone, a wake word ou o streaming da voz.
// =====================================================================
#include <Arduino.h>
#include <time.h>
#include <math.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include "planet_tex.h"    // textura da Terra (flash)
#include "display.h"
#include "ui_fonts.h"      // Space Grotesk e Inter, as mesmas fontes do Claude Design

// Log da tela: 0 = só o essencial (erros e avisos importantes); 1 = toques, tempos de quadro, memória do Clima
#define LOG_TELA 0
#define TLOG(...) do { if (LOG_TELA) Serial.printf(__VA_ARGS__); } while (0)

// Fontes suaves (VLW): carregadas uma vez e trocadas só pelo ponteiro
static lgfx::PointerWrapper s_w40, s_w24, s_w18, s_w12, s_w13, s_w11, s_w9, s_w36, s_w15, s_w12b, s_w10;
static lgfx::VLWfont F40, F24, F18, F12, F13, F11, F9, F36, F15, F12B, F10;
static void load_fonts() {
  s_w40.set(font_sg_bold_40, sizeof(font_sg_bold_40)); F40.loadFont(&s_w40);
  s_w24.set(font_sg_bold_24, sizeof(font_sg_bold_24)); F24.loadFont(&s_w24);
  s_w18.set(font_sg_bold_18, sizeof(font_sg_bold_18)); F18.loadFont(&s_w18);
  s_w12.set(font_inter_12, sizeof(font_inter_12));     F12.loadFont(&s_w12);
  s_w13.set(font_sg_bold_13, sizeof(font_sg_bold_13)); F13.loadFont(&s_w13);   // tela Música
  s_w11.set(font_inter_11, sizeof(font_inter_11));     F11.loadFont(&s_w11);
  s_w9.set(font_inter_9, sizeof(font_inter_9));        F9.loadFont(&s_w9);
  s_w36.set(font_sg_bold_36, sizeof(font_sg_bold_36)); F36.loadFont(&s_w36);   // tela Clima
  s_w15.set(font_sg_bold_15, sizeof(font_sg_bold_15)); F15.loadFont(&s_w15);
  s_w12b.set(font_inter_12_sb, sizeof(font_inter_12_sb)); F12B.loadFont(&s_w12b);
  s_w10.set(font_inter_10, sizeof(font_inter_10));     F10.loadFont(&s_w10);
}


#define TFT_SCLK 14
#define TFT_MOSI 13
#define TFT_MISO 21
#define TFT_DC   16
#define TFT_CS   15
#define TFT_RST  4
#ifndef TFT_DRIVER
#define TFT_DRIVER 1          // 1 = ST7789 (tela touch 2,8" TPM408), 0 = ILI9341 (tela antiga 2,4")
#endif
#ifndef TFT_INVERT
#define TFT_INVERT 0          // esta ST7789 (TPM408) já vem com as cores certas; 1 deixava tudo em negativo
#endif
// Touch resistivo XPT2046 em barramento próprio (SPI3), separado da tela
#define TOUCH_SCLK 7
#define TOUCH_MOSI 8
#define TOUCH_MISO 9
#define TOUCH_CS   5
#define TOUCH_IRQ  6
#define TOUCH_RAW_LEFT   3900  // calibração (valores brutos nas bordas da tela)
#define TOUCH_RAW_RIGHT  300
#define TOUCH_RAW_TOP    3930
#define TOUCH_RAW_BOTTOM 270
#ifndef TFT_ROTATION
#define TFT_ROTATION 3        // paisagem; a tela touch fica de cabeça para baixo com 1 (a antiga usava 1)
#endif
#ifndef TFT_SPI_HZ
#define TFT_SPI_HZ 40000000   // 40 MHz: estável com fios jumper (80 MHz dava artefatos). Se ainda falhar, use 26670000
#endif

class LGFX : public lgfx::LGFX_Device {
#if TFT_DRIVER == 1
  lgfx::Panel_ST7789 _panel;
#else
  lgfx::Panel_ILI9341 _panel;
#endif
  lgfx::Bus_SPI _bus;
  lgfx::Touch_XPT2046 _touch;
 public:
  LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = TFT_SPI_HZ;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = TFT_SCLK;
      cfg.pin_mosi = TFT_MOSI;
      cfg.pin_miso = TFT_MISO;
      cfg.pin_dc = TFT_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs = TFT_CS;
      cfg.pin_rst = TFT_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = 240;
      cfg.panel_height = 320;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = true;
      cfg.invert = TFT_INVERT;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      _panel.config(cfg);
    }
    {
      auto cfg = _touch.config();
      cfg.spi_host = SPI3_HOST;                  // barramento próprio: não disputa com a tela
      cfg.freq = 2500000;                        // 2,5 MHz (com 1 MHz o toque parou de ser detectado)
      cfg.pin_sclk = TOUCH_SCLK;
      cfg.pin_mosi = TOUCH_MOSI;
      cfg.pin_miso = TOUCH_MISO;
      cfg.pin_cs = TOUCH_CS;
      cfg.pin_int = -1;                          // sem o T_IRQ: a LovyanGFX tirava o pull-up dele e o touch ficava
                                                 // às vezes "morto" depois de gravar; agora detecta pela pressão
      cfg.bus_shared = false;
      // Calibração medida (03/12, botões da música): o bruto "x" vira a altura da tela, INVERTIDO
      // (~3930 em cima, ~270 embaixo); o bruto "y" vira a largura (3783 na esquerda, 378 na direita).
      cfg.x_min = 3930; cfg.x_max = 270;
      cfg.y_min = 300;  cfg.y_max = 3900;
      cfg.offset_rotation = 0;
      _touch.config(cfg);
      _panel.setTouch(&_touch);
    }
    setPanel(&_panel);
  }
};

static LGFX tft;
static LGFX_Sprite spr(&tft);
static bool s_ok = false;

static volatile UiState s_state = UI_IDLE;
static volatile float s_level = 0;          // alvo (vindo do áudio)
static float s_lvl = 0;                     // suavizado (usado no desenho)
static volatile int s_temp = -100;
static char s_desc[40] = "";
static char s_city[32] = "Caxias do Sul";
static uint32_t s_t = 0;                    // contador de quadros
static float s_tt = 0;                      // tempo da animação (1 unidade = 40 ms), independe dos fps

// ------------------------------ cores --------------------------------
struct Pal { uint32_t bg0, bg1, planet, text, muted, muted2, c1, c2, c3; };
// Temas (escolhidos na tela Configurações): 0 Nebulosa (escuro, violeta e rosa), 1 Claro (lavanda),
// 2 Grafite (cinza neutro com laranja).
// P = cores das cenas (repouso, ouvindo, falando...); U = cores dos menus (Configurações, Wi-Fi, Microfone,
// Diagnóstico). No tema Claro só os menus ficam claros: as cenas continuam com o céu escuro da Nebulosa.
#define N_TEMAS 3
static const Pal PALS[N_TEMAS] = {
  {0x08040F, 0x1A0F2E, 0x120B1F, 0xF3EEFB, 0xA79BC2, 0xCFC4E6, 0x8F7CFF, 0xFF6FAE, 0x5FE0D0},
  {0xEDE8F7, 0xF4F1FA, 0xF4F1FA, 0x1E1730, 0x6E6588, 0x4A4263, 0x6B54E8, 0xE0478F, 0x0F9C8F},
  {0x0A0B0D, 0x17191D, 0x121316, 0xF2F2F0, 0x9A9C9F, 0xC4C6C8, 0xF5A524, 0xE5484D, 0xA3E635},
};
static const char* const TEMA_NOME[N_TEMAS] = {"Nebulosa", "Claro", "Grafite"};
static Pal P = PALS[0];
static Pal U = PALS[0];
static bool s_ui_light = false;
static void apply_theme(int t) {
  U = PALS[t];
  P = t == 1 ? PALS[0] : PALS[t];
  s_ui_light = (t == 1);
}
static int s_tema = 0;
static volatile int s_tema_req = -1;           // pedido de troca (aplicado na tarefa da tela)

// Cores mais vivas na tela ST7789: aumenta a saturação (e um pouco o contraste) na hora de converter.
// As cores do código continuam as do Claude Design; 1.0 = sem ajuste.
#ifndef UI_SATURACAO
#define UI_SATURACAO 1.35f
#endif
#ifndef UI_CONTRASTE
#define UI_CONTRASTE 1.00f   // acima de 1 escurece o fundo violeta até ficar preto
#endif
static inline uint16_t c565(uint32_t rgb) {
  float r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
  float y = 0.299f * r + 0.587f * g + 0.114f * b;          // brilho (mantido)
  r = y + (r - y) * UI_SATURACAO; g = y + (g - y) * UI_SATURACAO; b = y + (b - y) * UI_SATURACAO;
  r = 128 + (r - 128) * UI_CONTRASTE; g = 128 + (g - 128) * UI_CONTRASTE; b = 128 + (b - 128) * UI_CONTRASTE;
  auto cl = [](float v) -> uint8_t { return v < 0 ? 0 : (v > 255 ? 255 : (uint8_t)(v + 0.5f)); };
  return lgfx::color565(cl(r), cl(g), cl(b));
}
static inline uint32_t mix(uint32_t a, uint32_t b, float t) {   // a -> b
  if (t < 0) t = 0; if (t > 1) t = 1;
  int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
  int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
  int r = ar + (int)lroundf((br - ar) * t);           // tudo em int: antes a subtração era sem sinal
  int g = ag + (int)lroundf((bg - ag) * t);           // e quando o canal diminuía a cor "estourava"
  int bl = ab + (int)lroundf((bb - ab) * t);          // (era isso que deixava as barras arco-íris)
  return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}
static inline uint16_t cm(uint32_t a, uint32_t b, float t) { return c565(mix(a, b, t)); }
static inline uint32_t ui_bg() { return U.planet; }                    // fundo das telas Wi-Fi/Config/Diagnóstico
static inline uint32_t ui_card() { return s_ui_light ? 0xFFFFFF : mix(U.planet, U.c1, 0.13f); }
static inline uint32_t ui_key() { return s_ui_light ? 0xE2DCF0 : mix(U.planet, U.c1, 0.22f); }

// ---------------------------- estrelas -------------------------------
#define N_STARS 40
static int16_t sx[N_STARS], sy[N_STARS];
static float sb[N_STARS], sp[N_STARS];
static void init_stars() {
  uint32_t seed = 7;
  for (int i = 0; i < N_STARS; i++) {
    seed = seed * 1103515245u + 12345u; sx[i] = (seed >> 8) % 320;
    seed = seed * 1103515245u + 12345u; sy[i] = (seed >> 8) % 175;
    seed = seed * 1103515245u + 12345u; sb[i] = 0.25f + ((seed >> 8) % 100) / 160.0f;
    seed = seed * 1103515245u + 12345u; sp[i] = ((seed >> 8) % 628) / 100.0f;
  }
}

// Nebulosa distante: manchas suaves de cor (círculos concêntricos quase da cor do fundo)
static void draw_nebula(LGFX_Sprite& g, int cx, int cy, int r, uint32_t col, float strength) {
  for (int k = 8; k >= 1; k--) {
    float t = strength * (1.0f - (k - 1) / 8.0f);
    g.fillEllipse(cx, cy, r * k / 8 + 6, (r * k / 8) * 2 / 3 + 4, cm(P.bg0, col, t));
  }
}

// Estrela cadente: a cada 17 s cruza o céu em 0,8 s com rastro
static void draw_meteor() {
  uint32_t ms = millis() % 17000;
  if (ms > 800) return;
  float p = ms / 800.0f;
  float hx = 30 + p * 170, hy = 12 + p * 52;
  for (int i = 0; i < 26; i++) {
    float q = i / 26.0f;
    int x = hx - q * 34, y = hy - q * 10.4f;
    spr.drawPixel(x, y, cm(P.bg0, 0xFFFFFF, (1 - q) * (1 - p * 0.6f)));
  }
  spr.fillCircle(hx, hy, 1, cm(P.bg0, 0xFFFFFF, 1 - p * 0.5f));
}

// Sonda Voyager em silhueta, atravessando o céu bem devagar (90 s)
static void draw_probe() {
  float p = (millis() % 90000) / 90000.0f;
  int x = -24 + p * 368, y = 44 + sinf(p * 6.28f) * 4;
  uint16_t body = cm(P.bg0, P.muted, 0.75f), dim = cm(P.bg0, P.muted, 0.45f);
  spr.drawLine(x - 16, y + 1, x - 3, y, dim);           // braço do magnetômetro
  spr.drawLine(x + 3, y + 1, x + 11, y + 5, dim);       // braço dos RTGs (gerador nuclear)
  spr.fillRect(x + 10, y + 4, 3, 3, dim);
  spr.fillRect(x - 3, y - 1, 6, 4, body);                // corpo
  spr.fillEllipse(x, y - 5, 7, 3, body);                 // antena parabólica
  spr.drawFastHLine(x - 6, y - 5, 13, cm(P.bg0, 0xFFFFFF, 0.55f));
  spr.drawPixel(x, y - 9, dim);                          // antena central
  spr.drawPixel(x, y - 10, dim);
}

// Repouso (v3130): cor do céu por linha e estado dos ícones/hora sobre o céu
static uint32_t s_sky[240];                          // cor do céu em cada linha (para estrelas, chuva, foguete)
static volatile bool s_idle_dirty = true;            // refazer o fundo do repouso
static uint32_t s_clock_bg = 0x08040F;               // cor do céu atrás da hora (para a troca suave dos dígitos)
static bool s_icons_sky = false;                     // ícones do canto desenhados sobre o céu do repouso
static float s_icons_lit = 0;

// Fundos fixos (degradê, nebulosas e planeta) desenhados UMA vez em sprites da PSRAM.
// A cada quadro só copiamos o fundo pronto (memcpy) e desenhamos o que se move por cima.
static LGFX_Sprite bgIdle(&tft), bgPlain(&tft);
static bool s_bg_ok = false;
static void build_backgrounds() {
  LGFX_Sprite* bgs[2] = {&bgIdle, &bgPlain};
  for (int k = 0; k < 2; k++) {
    LGFX_Sprite& g = *bgs[k];
    g.setPsram(true);
    g.setColorDepth(16);
    if (!g.getBuffer() && !g.createSprite(320, 240)) { Serial.println("[TELA] Sem memória para o fundo em cache."); return; }
    for (int y = 0; y < 240; y += 4) g.fillRect(0, y, 320, 4, cm(P.bg0, P.bg1, y / 240.0f));
    if (k == 0) s_idle_dirty = true;                     // repouso: céu e planeta refeitos em screen_idle()
  }
  s_bg_ok = true;
}

static void draw_background(bool planet) {
  if (s_bg_ok) memcpy(spr.getBuffer(), (planet ? bgIdle : bgPlain).getBuffer(), 320 * 240 * 2);
  else for (int y = 0; y < 240; y += 8) spr.fillRect(0, y, 320, 8, cm(P.bg0, P.bg1, y / 240.0f));
  for (int i = 0; i < N_STARS; i++) {
    float o = sb[i] * (0.6f + 0.4f * sinf(s_tt * 0.12f + sp[i]));
    spr.drawPixel(sx[i], sy[i], cm(P.bg0, 0xFFFFFF, o));
  }
  if (planet) {                                         // estrelas maiores com brilho em cruz
    static const int16_t bx[] = {36, 212, 278, 120};
    static const int16_t by[] = {120, 28, 132, 22};
    for (int i = 0; i < 4; i++) {
      float o = 0.55f + 0.45f * sinf(s_tt * 0.07f + i * 2.1f);
      uint16_t c = cm(P.bg0, 0xFFFFFF, o), c2 = cm(P.bg0, 0xFFFFFF, o * 0.45f);
      spr.drawPixel(bx[i], by[i], c);
      spr.drawPixel(bx[i] - 1, by[i], c2); spr.drawPixel(bx[i] + 1, by[i], c2);
      spr.drawPixel(bx[i], by[i] - 1, c2); spr.drawPixel(bx[i], by[i] + 1, c2);
      spr.drawPixel(bx[i] - 2, by[i], cm(P.bg0, 0xFFFFFF, o * 0.2f)); spr.drawPixel(bx[i] + 2, by[i], cm(P.bg0, 0xFFFFFF, o * 0.2f));
    }
    draw_meteor();
    draw_probe();
  }
}

static void draw_orb(int cx, int cy, float r, uint32_t base) {
  for (int k = 6; k >= 1; k--) {                        // halo -> núcleo branco
    float rr = r * (0.35f + 0.65f * k / 6.0f) + (k == 6 ? r * 0.5f : 0);
    float t = (float)(7 - k) / 6.0f;
    uint32_t col = (k > 3) ? mix(P.bg1, base, t * 1.4f) : mix(base, 0xFFFFFF, (4 - k) / 3.0f);
    spr.fillCircle(cx, cy, (int)rr, c565(col));
  }
}

// ----------------------------- telas ---------------------------------
static const char* DIAS[] = {"domingo", "segunda", "terça", "quarta", "quinta", "sexta", "sábado"};
static const char* MESES[] = {"janeiro", "fevereiro", "março", "abril", "maio", "junho", "julho",
                              "agosto", "setembro", "outubro", "novembro", "dezembro"};

// Ícones do canto de cima: engrenagem (Configurações), Wi-Fi e microfone — mesmo tamanho, alinhados
// no centro (y = ICON_Y) e com 34 px entre eles; cada um tem uma área de toque de 34 x 46 px.
#define ICON_Y 22
static const int ICON_X[3] = {234, 268, 302};
static volatile bool s_mic_muted = false;          // microfone desligado pela tela do Mic
static void icon_gear(int cx, int cy, float s, uint16_t c, uint16_t hole) {
  for (int k = 0; k < 8; k++) { float a = k * 0.7854f + 0.39f; spr.fillCircle(cx + cosf(a) * 7.5f * s, cy + sinf(a) * 7.5f * s, (int)(2.2f * s + 0.5f), c); }
  spr.fillCircle(cx, cy, (int)(6.2f * s), c);
  spr.fillCircle(cx, cy, (int)(2.6f * s + 0.5f), hole);
}
static void icon_wifi(int cx, int cy, float s, uint16_t c, bool off, uint16_t slash) {
  int by = cy + (int)(6 * s);                            // base dos arcos: o desenho fica centrado em cy
  spr.fillArc(cx, by, (int)(12 * s), (int)(10 * s), 225, 315, c);
  spr.fillArc(cx, by, (int)(7.5f * s), (int)(5.5f * s), 225, 315, c);
  spr.fillCircle(cx, by - (int)(1.5f * s), (int)(2 * s + 0.5f), c);
  if (off) spr.drawWideLine(cx - 9 * s, cy - 8 * s, cx + 9 * s, cy + 8 * s, 0.9f * s, slash);
}
static void icon_mic(int cx, int cy, float s, uint16_t c, bool muted, uint16_t slash) {
  spr.fillRoundRect(cx - (int)(3.5f * s), cy - (int)(9 * s), (int)(7 * s) + 1, (int)(11 * s), (int)(3.5f * s), c);   // cápsula
  spr.fillArc(cx, cy - (int)(2 * s), (int)(7.5f * s), (int)(6 * s), 10, 170, c);                                       // suporte
  spr.fillRect(cx - (int)(0.6f * s), cy + (int)(5 * s), (int)(1.2f * s) + 1, (int)(3 * s), c);                        // haste
  spr.fillRect(cx - (int)(4 * s), cy + (int)(8 * s), (int)(8 * s) + 1, (int)(1.2f * s) + 1, c);                       // base
  if (muted) spr.drawWideLine(cx - 9 * s, cy - 9 * s, cx + 9 * s, cy + 9 * s, 0.9f * s, slash);
}
static void draw_status_icons() {
  bool wifi = WiFi.status() == WL_CONNECTED;
  uint16_t on = c565(P.muted), off = cm(P.bg1, P.muted, 0.35f), hole = cm(P.bg0, P.bg1, 0.08f);
  if (s_icons_sky) {                                    // repouso: sobre o céu (brancos de dia)
    uint32_t sk = s_sky[ICON_Y];
    on = c565(s_icons_lit > 0.5f ? P.text : P.muted); off = c565(mix(sk, P.muted, 0.35f)); hole = c565(sk);
  }
  icon_gear(ICON_X[0], ICON_Y, 1.0f, on, hole);
  icon_wifi(ICON_X[1], ICON_Y, 1.0f, wifi ? on : off, !wifi, c565(P.c2));
  bool mu = s_mic_muted;
  icon_mic(ICON_X[2], ICON_Y, 1.0f, mu ? c565(P.c2) : on, mu, c565(P.c2));
}

// Hora com transição suave: quando um dígito muda, o antigo some e o novo aparece em 0,7 s
// (só os dígitos que mudaram; os outros ficam parados).
static void draw_clock(const char* hh, int x0, int y) {
  static char shown[8] = "", old[8] = "";
  static uint32_t changed = 0;
  if (strcmp(hh, shown) != 0) {
    strcpy(old, shown[0] ? shown : hh);
    strcpy(shown, hh);
    changed = millis();
  }
  float p = (millis() - changed) / 700.0f;
  if (p >= 1.0f || strcmp(old, shown) == 0) {
    spr.setTextColor(c565(P.text));
    spr.drawString(shown, x0, y);
    return;
  }
  p = p * p * (3 - 2 * p);                                // suaviza o início e o fim
  char buf[2] = {0, 0};
  int xn = x0, xo = x0;
  size_t n = strlen(shown), no = strlen(old);
  for (size_t i = 0; i < n || i < no; i++) {
    char cn = i < n ? shown[i] : 0, co = i < no ? old[i] : 0;
    if (cn && cn == co && xn == xo) {                     // dígito igual: desenha normal
      buf[0] = cn; spr.setTextColor(c565(P.text)); spr.drawString(buf, xn, y);
    } else {
      if (co) { buf[0] = co; spr.setTextColor(cm(s_clock_bg, P.text, 1 - p)); spr.drawString(buf, xo, y - (int)(p * 6)); }
      if (cn) { buf[0] = cn; spr.setTextColor(cm(s_clock_bg, P.text, p)); spr.drawString(buf, xn, y + (int)((1 - p) * 6)); }
    }
    if (co) { buf[0] = co; xo += spr.textWidth(buf); }
    if (cn) { buf[0] = cn; xn += spr.textWidth(buf); }
  }
}

static void screen_listen(bool thinking) {
  draw_background(false);
  const int cx = 160, cy = 100;
  float lv = thinking ? 0.15f : s_lvl;
  // anéis de sonar saindo do centro
  for (int i = 0; i < 4; i++) {
    float p = fmodf(s_tt * (thinking ? 0.006f : 0.012f) + i / 4.0f, 1.0f);
    int r = 28 + p * 70;
    uint32_t col = (i & 1) ? P.c2 : P.c1;
    spr.drawCircle(cx, cy, r, cm(P.bg1, col, 0.8f * (1 - p)));
    if (p < 0.5f) spr.drawCircle(cx, cy, r + 1, cm(P.bg1, col, 0.5f * (1 - p)));
  }
  // equalizador circular (some no "pensando")
  if (!thinking) {
    for (int i = 0; i < 36; i++) {
      float ang = i * 2 * PI / 36 - PI / 2;
      float wob = 0.5f + 0.5f * sinf(s_tt * 0.3f + i * 1.7f) * sinf(s_tt * 0.13f + i * 0.6f);
      float len = 3 + wob * 16 * lv;
      int x0 = cx + cosf(ang) * 30, y0 = cy + sinf(ang) * 30;
      int x1 = cx + cosf(ang) * (30 + len), y1 = cy + sinf(ang) * (30 + len);
      spr.drawWideLine(x0, y0, x1, y1, 1.0f, c565(P.c2));
    }
  } else {                                              // pensando: arco girando
    float a0 = s_tt * 0.15f;
    for (int i = 0; i < 20; i++) {
      float a = a0 + i * 0.08f;
      spr.fillCircle(cx + cosf(a) * 36, cy + sinf(a) * 36, 2, cm(P.bg1, P.c2, i / 20.0f));
    }
  }
  draw_orb(cx, cy, 16 + lv * 7, P.c1);
  spr.setFont(&F18);                                      // Space Grotesk Bold 18
  spr.setTextColor(c565(P.text));
  spr.setTextDatum(textdatum_t::baseline_center);
  spr.drawString(thinking ? "…" : "Ouvindo…", 160, 222);
}

// ---------------------------- FALANDO --------------------------------
// Igual à tela "Falando" do Claude Design (Nebulosa): barras finas espelhadas no centro, com
// gradiente violeta -> ciano -> rosa que some nas bordas, sobre o fundo liso (sem estrelas).
// Só a faixa das barras é redesenhada e enviada à tela a cada quadro.
#define SPK_Y0 50
#define SPK_Y1 191
static const int MID_B = 120;            // centro das barras
static uint32_t s_gx[320];               // cor de cada coluna (gradiente do Design)
static float s_ga[320];                  // opacidade de cada coluna (some nas bordas)
static float s_env[320];                 // envelope da altura: 0 nas bordas, 1 no meio
static bool s_spk_init = false;
static float s_ph = 0;                   // fase acumulada (não pula quando o volume muda)
static uint32_t s_ph_ms = 0;

static void speak_init() {
  for (int x = 0; x < 320; x++) {
    float u = x / 320.0f;                // paradas: 0 / 0.15 violeta, 0.5 ciano, 0.85 / 1 rosa
    if (u < 0.15f)      { s_gx[x] = P.c1; s_ga[x] = u / 0.15f; }
    else if (u < 0.5f)  { s_gx[x] = mix(P.c1, P.c3, (u - 0.15f) / 0.35f); s_ga[x] = 1; }
    else if (u < 0.85f) { s_gx[x] = mix(P.c3, P.c2, (u - 0.5f) / 0.35f); s_ga[x] = 1; }
    else                { s_gx[x] = P.c2; s_ga[x] = (1 - u) / 0.15f; }
    s_ga[x] *= 0.85f;                    // opacidade do grupo no Design
    float d = (x - 160) / 160.0f, e = 1 - d * d;
    s_env[x] = e * e;
  }
  s_spk_init = true;
}

static void speak_background(bool band) {
  uint16_t* dst = (uint16_t*)spr.getBuffer();
  if (!s_bg_ok) { for (int y = 0; y < 240; y += 8) spr.fillRect(0, y, 320, 8, cm(P.bg0, P.bg1, y / 240.0f)); return; }
  uint16_t* src = (uint16_t*)bgPlain.getBuffer();
  if (band) memcpy(dst + SPK_Y0 * 320, src + SPK_Y0 * 320, (SPK_Y1 - SPK_Y0) * 320 * 2);
  else memcpy(dst, src, 320 * 240 * 2);
}

static void screen_speak(bool band) {
  if (!s_spk_init) speak_init();
  speak_background(band);
  uint32_t now = millis();
  float dtf = s_ph_ms ? (now - s_ph_ms) / 40.0f : 0;
  if (dtf > 3) dtf = 3;
  s_ph_ms = now;
  s_ph += dtf * 1.4f * (1.0f + 0.8f * s_lvl);           // mesma velocidade do Design; fala alta = um pouco mais rápido
  const float ph = s_ph;
  const float vol = 0.10f + 0.90f * s_lvl;              // altura segue a voz real

  uint32_t bgb = mix(P.bg0, P.bg1, MID_B / 240.0f);
  for (int x = 8; x < 312; x += 4) {
    float n = fabsf(sinf(x * 0.21f + ph * 0.23f) * sinf(x * 0.057f - ph * 0.13f + 1.0f));
    float hf = 64.0f * vol * s_env[x] * (0.25f + 0.75f * n);
    int h = (int)hf;
    if (h < 1) h = 1;
    uint16_t c = cm(bgb, s_gx[x], s_ga[x]);
    uint16_t ce = cm(bgb, s_gx[x], s_ga[x] * 0.45f);     // cantos arredondados (rx = 1)
    int top = MID_B - h, len = h * 2 + 1;
    if (len >= 3) {
      spr.fillRect(x, top + 1, 2, len - 2, c);
      spr.drawPixel(x, top, ce); spr.drawPixel(x + 1, top, ce);
      spr.drawPixel(x, top + len - 1, ce); spr.drawPixel(x + 1, top + len - 1, ce);
    } else spr.fillRect(x, top, 2, len, c);
  }
}

// ---------------------------- MÚSICA ---------------------------------
// Igual à tela "Música" do Claude Design: cores do Spotify, capa quadrada 200x200 à esquerda,
// nome e artista embaixo, botões e barra de progresso à direita.
struct MusicInfo { char title[96], artist[96], album[96]; bool playing, conn; uint32_t dur, pos, at; };
static MusicInfo s_mu = {};
static portMUX_TYPE s_mu_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_mu_last_play = 0;
static volatile bool s_mu_dirty = true;
static LGFX_Sprite cover(&tft), cover_old(&tft); // capa atual e a anterior (para a transição)
static bool s_cover_ready = false;
static uint32_t s_fade_t0 = 0;                   // início da transição entre capas
#define COVER_FADE_MS 250                         // troca de capa: mistura suave (a nova aparece por cima)
static volatile int s_cov_dir = 1;               // 1 = vem da direita (próxima), -1 = da esquerda (anterior)
static int s_fade_dir = 1;                       // direção da transição em andamento
static uint8_t* s_cover_jpg = nullptr;           // imagem recebida (PSRAM), decodificada na tarefa da tela
static volatile size_t s_cover_len = 0;
static volatile bool s_cover_new = false;
#define COVER_BUF_MAX (160 * 1024)

#define COV 240                                  // capa de ponta a ponta (240x240, encostada à esquerda)
static volatile bool s_mu_hide = false;          // tocou no ‹ / na capa: volta ao início com a música tocando
static bool music_on() {                         // tem música (tocando ou pausada há menos de 1 min)
  bool on = s_mu.conn && s_mu.title[0] && (s_mu.playing || millis() - s_mu_last_play < 60000);
  if (!on) s_mu_hide = false;                    // acabou: na próxima música o player abre de novo
  return on;
}
static bool music_active() { return music_on() && !s_mu_hide; }

// Sem capa na internet: em vez de "sem arte", gera uma arte própria (degradê da paleta Nebulosa,
// cores escolhidas pelo nome do álbum, com as iniciais). Cada álbum fica sempre com a mesma arte.
static void utf8_initial(const char* w, char* out, int& o) {   // 1ª letra (inclui acentos em UTF-8)
  int n = 1;
  if (((uint8_t)w[0] & 0xE0) == 0xC0) n = 2; else if (((uint8_t)w[0] & 0xF0) == 0xE0) n = 3;
  for (int i = 0; i < n && w[i]; i++) out[o++] = (n == 1 && w[i] >= 'a' && w[i] <= 'z') ? w[i] - 32 : w[i];
}
static void draw_cover_placeholder(LGFX_Sprite& g) {
  MusicInfo m;
  portENTER_CRITICAL(&s_mu_mux); m = s_mu; portEXIT_CRITICAL(&s_mu_mux);
  const char* name = m.album[0] ? m.album : m.title;
  uint32_t h = 2166136261u;
  for (const char* p = name; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
  for (const char* p = m.artist; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
  static const uint32_t C[] = {0x8F7CFF, 0xFF6FAE, 0x5FE0D0, 0x7A8CFF, 0xF5B841, 0x5CC8F0};
  uint32_t c1 = C[h % 6], c2 = C[(h / 6 + 1 + (h % 6)) % 6];
  if (c2 == c1) c2 = C[(h % 6 + 3) % 6];
  uint32_t dark = 0x120B1F;
  for (int y = 0; y < COV; y++) {                // degradê na diagonal, escurecendo embaixo
    for (int x = 0; x < COV; x += 4) {
      float t = (x + y) / (2.0f * COV - 2);
      uint32_t c = mix(mix(c1, c2, t), dark, 0.25f + 0.45f * (y / (COV - 1.0f)));
      g.drawFastHLine(x, y, 4, c);
    }
  }
  g.fillCircle(COV * 3 / 4, COV * 6 / 25, COV * 3 / 10, mix(c1, 0xFFFFFF, 0.10f));   // brilho suave
  g.fillCircle(COV * 3 / 4, COV * 6 / 25, COV * 11 / 50, mix(c1, 0xFFFFFF, 0.18f));
  char ini[12]; int o = 0;
  if (name[0]) {
    utf8_initial(name, ini, o);
    const char* sp = strchr(name, ' ');
    while (sp && sp[1] == ' ') sp++;
    if (sp && sp[1] && sp[1] != '(' && sp[1] != '-') utf8_initial(sp + 1, ini, o);
  }
  ini[o] = 0;
  if (o) {
    g.setFont(&F40);
    g.setTextDatum(textdatum_t::middle_center);
    g.setTextColor((uint32_t)0xFFFFFF);
    g.drawString(ini, COV / 2, COV / 2 - 10);
  }
}

static bool cover_init() {
  if (s_cover_ready) return true;
  for (LGFX_Sprite* g : {&cover, &cover_old}) {
    g->setPsram(true); g->setColorDepth(16);
    if (!g->createSprite(COV, COV)) return false;
    draw_cover_placeholder(*g);
  }
  s_cover_ready = true;
  return true;
}

// Largura/altura da imagem (JPEG: marcador SOF; PNG: cabeçalho IHDR).
static void img_size(const uint8_t* d, size_t n, int& w, int& h) {
  w = h = 0;
  if (n > 24 && d[0] == 0x89 && d[1] == 'P') { w = (d[16] << 24) | (d[17] << 16) | (d[18] << 8) | d[19]; h = (d[20] << 24) | (d[21] << 16) | (d[22] << 8) | d[23]; return; }
  for (size_t i = 2; i + 9 < n; ) {
    if (d[i] != 0xFF) { i++; continue; }
    uint8_t m = d[i + 1];
    if (m >= 0xC0 && m <= 0xC3) { h = (d[i + 5] << 8) | d[i + 6]; w = (d[i + 7] << 8) | d[i + 8]; return; }
    if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
    i += 2 + ((d[i + 2] << 8) | d[i + 3]);        // pula o segmento
  }
}

// Realça a capa: saturação +30% e um pouco mais de contraste (feito uma vez por capa, ~10 ms).
#define COVER_SAT 333                            // 256 = original; 333 = +30%
#define COVER_CON 272                            // 256 = original; 272 = +6% de contraste
static void cover_vivid(LGFX_Sprite& g) {
  uint16_t* p = (uint16_t*)g.getBuffer();
  for (int i = 0; i < COV * COV; i++) {
    uint16_t u = __builtin_bswap16(p[i]);          // sprite guarda RGB565 invertido
    int r = ((u >> 11) & 31) << 3, gg = ((u >> 5) & 63) << 2, b = (u & 31) << 3;
    int y = (77 * r + 150 * gg + 29 * b) >> 8;     // brilho (luma)
    r = y + (((r - y) * COVER_SAT) >> 8);
    gg = y + (((gg - y) * COVER_SAT) >> 8);
    b = y + (((b - y) * COVER_SAT) >> 8);
    r = 128 + (((r - 128) * COVER_CON) >> 8);
    gg = 128 + (((gg - 128) * COVER_CON) >> 8);
    b = 128 + (((b - 128) * COVER_CON) >> 8);
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    gg = gg < 0 ? 0 : (gg > 255 ? 255 : gg);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
    p[i] = __builtin_bswap16((uint16_t)(((r >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3)));
  }
}

static void cover_update() {
  if (!s_cover_new) return;
  if (cover_init()) {
    memcpy(cover_old.getBuffer(), cover.getBuffer(), COV * COV * 2);   // a atual vira a "de saída"
    bool ok = false;
    if (s_cover_len && s_cover_jpg) {
      cover.fillScreen(0x242424u);
      int w = 0, h = 0;
      img_size(s_cover_jpg, s_cover_len, w, h);
      int mx = w > h ? w : h;
      float sc = mx > 0 ? (float)COV / (float)mx : 1.0f;   // ajusta a capa (250, 300, 600 px...) para 240
      if (s_cover_jpg[0] == 0x89 && s_cover_jpg[1] == 'P') ok = cover.drawPng(s_cover_jpg, s_cover_len, 0, 0, COV, COV, 0, 0, sc, sc);
      else ok = cover.drawJpg(s_cover_jpg, s_cover_len, 0, 0, COV, COV, 0, 0, sc, sc);
      if (!ok) Serial.println("[TELA] Capa: imagem não decodificada.");
    }
    if (ok) cover_vivid(cover);                         // cores mais vivas (a tela deixa a capa apagada)
    if (!ok) draw_cover_placeholder(cover);
    s_fade_t0 = millis();                                // começa a transição suave
    s_fade_dir = s_cov_dir; s_cov_dir = 1;               // "anterior" vale só para esta troca
  }
  s_cover_new = false;
  s_mu_dirty = true;
}

static bool cover_fading() { return s_cover_ready && millis() - s_fade_t0 < COVER_FADE_MS; }

// Copia a capa para a tela; durante a transição mistura a anterior com a nova (pixel a pixel).
static void draw_cover(int x0, int y0, uint32_t bg) {
  if (!s_cover_ready) { cover_init(); }
  if (!s_cover_ready) return;
  uint16_t* dst = (uint16_t*)spr.getBuffer();
  const uint16_t* a = (const uint16_t*)cover_old.getBuffer();
  const uint16_t* b = (const uint16_t*)cover.getBuffer();
  uint32_t el = millis() - s_fade_t0;
  if (el >= COVER_FADE_MS) {
    for (int y = 0; y < COV; y++) memcpy(dst + (y0 + y) * 320 + x0, b + y * COV, COV * 2);
  } else {
    float f = (float)el / COVER_FADE_MS;               // capa antiga se mistura com a nova (como antes)
    f = f * f * (3 - 2 * f);                              // suaviza começo e fim
    int w = (int)(f * 256);
    for (int y = 0; y < COV; y++) {
      uint16_t* d = dst + (y0 + y) * 320 + x0;
      const uint16_t* pa = a + y * COV;
      const uint16_t* pb = b + y * COV;
      for (int x = 0; x < COV; x++) {
        uint16_t ua = __builtin_bswap16(pa[x]), ub = __builtin_bswap16(pb[x]);   // sprite guarda RGB565 invertido
        int r = (((ua >> 11) & 31) * (256 - w) + ((ub >> 11) & 31) * w) >> 8;
        int g = (((ua >> 5) & 63) * (256 - w) + ((ub >> 5) & 63) * w) >> 8;
        int bl = ((ua & 31) * (256 - w) + (ub & 31) * w) >> 8;
        d[x] = __builtin_bswap16((uint16_t)((r << 11) | (g << 5) | bl));
      }
    }
  }
  const int r = 0;                                      // capa quadrada (encostada no canto da tela)
  for (int dy = 0; dy < r; dy++)
    for (int dx = 0; dx < r; dx++) {
      int ex = r - dx, ey = r - dy;
      if (ex * ex + ey * ey > r * r) {
        spr.drawPixel(x0 + dx, y0 + dy, c565(bg));          spr.drawPixel(x0 + COV - 1 - dx, y0 + dy, c565(bg));
        spr.drawPixel(x0 + dx, y0 + COV - 1 - dy, c565(bg));    spr.drawPixel(x0 + COV - 1 - dx, y0 + COV - 1 - dy, c565(bg));
      }
    }
}

// Japonês/chinês (ex.: "ESPRIT 空想") e coreano: as fontes da tela só têm o alfabeto latino, então esses
// trechos usam as fontes efont 12 px que já vêm na LovyanGFX (ficam na flash, só as usadas entram).
static uint32_t utf8_cp(const char* s, int& n) {
  uint8_t c = (uint8_t)s[0];
  if (c < 0x80) { n = 1; return c; }
  if ((c & 0xE0) == 0xC0 && s[1]) { n = 2; return ((c & 0x1F) << 6) | (s[1] & 0x3F); }
  if ((c & 0xF0) == 0xE0 && s[1] && s[2]) { n = 3; return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); }
  if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) { n = 4; return ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); }
  n = 1; return '?';
}
static int cjk_kind(uint32_t cp) {               // 0 = fonte normal, 1 = japonês/chinês, 2 = coreano
  if ((cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3130 && cp <= 0x318F)) return 2;
  if ((cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF00 && cp <= 0xFFEF)) return 1;
  return 0;
}
static bool has_cjk(const char* s) {
  for (int n; *s; s += n) if (cjk_kind(utf8_cp(s, n))) return true;
  return false;
}
// Desenha (ou só mede, se draw=false) o texto trocando de fonte em cada trecho.
static int mixed_run(const char* str, int x, int y, bool draw, const lgfx::IFont* base) {
  int w = 0;
  const char* p = str;
  char seg[100];
  while (*p) {
    int n; int k = cjk_kind(utf8_cp(p, n));
    int len = 0;
    while (*p) {
      int m; if (cjk_kind(utf8_cp(p, m)) != k) break;
      if (len + m >= (int)sizeof(seg)) break;
      memcpy(seg + len, p, m); len += m; p += m;
    }
    seg[len] = 0;
    if (!len) { p += n; continue; }
    spr.setFont(k == 2 ? (const lgfx::IFont*)&fonts::efontKR_12 : k == 1 ? (const lgfx::IFont*)&fonts::efontJA_12 : base);
    if (draw) spr.drawString(seg, x + w, y);
    w += spr.textWidth(seg);
  }
  spr.setFont(base);
  return w;
}
static void draw_mixed(const char* str, int x, int y, int maxw) {
  const lgfx::IFont* base = spr.getFont();
  textdatum_t d = spr.getTextDatum();
  char b[104];
  strncpy(b, str, 95); b[95] = 0;
  int w = mixed_run(b, 0, 0, false, base);
  if (w > maxw) {                                // corta com "…"
    int n = strlen(b);
    while (n > 0) {
      n--;
      while (n > 0 && ((uint8_t)b[n] & 0xC0) == 0x80) n--;
      b[n] = 0;
      char t[108]; snprintf(t, sizeof(t), "%s…", b);
      w = mixed_run(t, 0, 0, false, base);
      if (w <= maxw) { strcpy(b, t); break; }
    }
  }
  int h = (int)d & 3;                            // 0 esquerda, 1 centro, 2 direita
  int x0 = h == 1 ? x - w / 2 : h == 2 ? x - w : x;
  spr.setTextDatum((textdatum_t)((int)d & ~3));
  mixed_run(b, x0, y, true, base);
  spr.setTextDatum(d);
}

static void draw_trunc(const char* str, int x, int y, int maxw) {
  if (has_cjk(str)) { draw_mixed(str, x, y, maxw); return; }
  if (spr.textWidth(str) <= maxw) { spr.drawString(str, x, y); return; }
  char b[100];
  strncpy(b, str, 90); b[90] = 0;
  int n = strlen(b);
  while (n > 0) {
    n--;
    while (n > 0 && ((uint8_t)b[n] & 0xC0) == 0x80) n--;   // não corta no meio de um caractere UTF-8
    b[n] = 0;
    char t[104];
    snprintf(t, sizeof(t), "%s…", b);
    if (spr.textWidth(t) <= maxw) { spr.drawString(t, x, y); return; }
  }
}

static void fmt_time(char* o, size_t sz, uint32_t ms) {
  uint32_t s = ms / 1000;
  snprintf(o, sz, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

// Escurece pixels do sprite (faixa e botões "translúcidos" por cima da capa). keep: 0..256.
static void darken_px(uint16_t* d, int keep) {
  uint16_t u = __builtin_bswap16(*d);                   // sprite guarda RGB565 invertido
  int r = (((u >> 11) & 31) * keep) >> 8, g = (((u >> 5) & 63) * keep) >> 8, b = ((u & 31) * keep) >> 8;
  *d = __builtin_bswap16((uint16_t)((r << 11) | (g << 5) | b));
}
static void darken_rect(int x0, int y0, int w, int h, int keep) {
  uint16_t* buf = (uint16_t*)spr.getBuffer();
  for (int y = y0; y < y0 + h; y++) for (int x = x0; x < x0 + w; x++) darken_px(buf + y * 320 + x, keep);
}
static void darken_circle(int cx, int cy, int r, int keep) {
  uint16_t* buf = (uint16_t*)spr.getBuffer();
  for (int dy = -r; dy <= r; dy++) for (int dx = -r; dx <= r; dx++)
    if (dx * dx + dy * dy <= r * r) darken_px(buf + (cy + dy) * 320 + cx + dx, keep);
}
// Cores do player: as do Spotify (verde #1ED760, fundo #121212); no tema Claro o fundo fica claro.
struct MuPal { uint32_t bg, card, icon, muted; };
static MuPal mu_pal() {
  if (s_ui_light) return {0xF4F1FA, 0xE4DEF0, 0x1E1730, 0x6E6588};
  return {0x121212, 0x242424, 0xFFFFFF, 0xB3B3B3};
}
// Capa 240x240 + faixa escura com nome/artista + barra de progresso + botão ‹ (tudo dentro da capa).
static void music_cover_layer(const MusicInfo& m, uint32_t pos) {
  const uint32_t GREEN = 0x1ED760;
  MuPal c = mu_pal();
  draw_cover(0, 0, c.bg);
  darken_rect(0, 190, COV, 46, 80);                      // faixa do texto: escura por igual (~70%), sem degradê
  spr.setTextDatum(textdatum_t::baseline_left);
  const uint16_t SH = c565(0x000000);
  spr.setFont(&F18);                                     // música: Space Grotesk 18 (a de 15 só tinha números)
  spr.setTextColor(SH); draw_trunc(m.title, 13, 214, COV - 24);
  spr.setTextColor(c565(0xFFFFFF)); draw_trunc(m.title, 12, 213, COV - 24);
  spr.setFont(&F12);                                     // artista: cinza claro, com sombra
  spr.setTextColor(SH); draw_trunc(m.artist, 13, 231, COV - 24);
  spr.setTextColor(c565(0xD9D9D9)); draw_trunc(m.artist, 12, 230, COV - 24);
  spr.fillRect(0, 236, COV, 4, c565(0x3E3E3E));          // progresso de ponta a ponta, embaixo da capa
  if (m.dur && m.pos != 0xFFFFFFFFu) spr.fillRect(0, 236, (int)((uint64_t)COV * pos / m.dur), 4, c565(GREEN));   // sem posição: barra vazia
  darken_circle(18, 18, 12, 128);                        // botão voltar ‹
  spr.drawWideLine(21, 12, 15, 18, 1.2f, c565(0xFFFFFF));
  spr.drawWideLine(15, 18, 21, 24, 1.2f, c565(0xFFFFFF));
}
static void screen_music() {
  const uint32_t GREEN = 0x1ED760;
  MuPal c = mu_pal();
  MusicInfo m;
  portENTER_CRITICAL(&s_mu_mux); m = s_mu; portEXIT_CRITICAL(&s_mu_mux);
  uint32_t pos = m.pos + (m.playing ? millis() - m.at : 0);
  if (m.dur && pos > m.dur) pos = m.dur;
  spr.fillScreen(c565(c.bg));
  music_cover_layer(m, pos);

  // coluna da direita: anterior, tocar/pausar (verde Spotify), próxima
  const int cx = 280;
  uint16_t ic = c565(c.icon);
  spr.fillCircle(cx, 58, 18, c565(c.card));
  spr.fillTriangle(cx + 5, 51, cx + 5, 65, cx - 4, 58, ic);
  spr.fillRect(cx - 8, 51, 2, 14, ic);
  spr.fillCircle(cx, 120, 24, c565(GREEN));
  uint16_t pc = c565(s_ui_light ? 0xFFFFFF : c.bg);
  if (m.playing) { spr.fillRoundRect(cx - 7, 111, 4, 18, 1, pc); spr.fillRoundRect(cx + 3, 111, 4, 18, 1, pc); }
  else spr.fillTriangle(cx - 5, 110, cx - 5, 130, cx + 9, 120, pc);
  spr.fillCircle(cx, 182, 18, c565(c.card));
  spr.fillTriangle(cx - 5, 175, cx - 5, 189, cx + 4, 182, ic);
  spr.fillRect(cx + 6, 175, 2, 14, ic);

  char t1[12], t2[12], tt[28];
  fmt_time(t1, sizeof(t1), pos);
  fmt_time(t2, sizeof(t2), m.dur);
  if (m.pos == 0xFFFFFFFFu) snprintf(tt, sizeof(tt), "%s", m.dur ? t2 : "");   // aparelho sem posição: só a duração
  else snprintf(tt, sizeof(tt), "%s / %s", t1, m.dur ? t2 : "--:--");
  spr.setFont(&F9); spr.setTextColor(c565(c.muted));
  spr.setTextDatum(textdatum_t::baseline_center); spr.drawString(tt, cx, 226);
}

// Na tela inicial, com o player fechado: equalizador verde no topo (entre o relógio e os ícones).
// As barrinhas mexem enquanto toca e param quando pausa; tocar abre o player de novo.
#define MU_CHIP_X 140
#define MU_CHIP_Y 10
static void draw_mu_chip() {
  if (!s_mu_hide || !music_on()) return;
  bool tocando = s_mu.playing;
  spr.fillRoundRect(MU_CHIP_X, MU_CHIP_Y, 52, 24, 12, c565(0x121212));
  uint16_t g = c565(0x1ED760);
  static const float FASE[4] = {0.0f, 1.7f, 3.1f, 4.6f};
  static const float VEL[4] = {0.31f, 0.43f, 0.27f, 0.37f};
  for (int i = 0; i < 4; i++) {
    int h = tocando ? 4 + (int)(5.0f * (1.0f + sinf(s_tt * VEL[i] + FASE[i]))) : 4;   // 4..14 px
    spr.fillRoundRect(MU_CHIP_X + 12 + i * 7, MU_CHIP_Y + 18 - h, 4, h, 1, g);
  }
}

// ---------------------------- CLIMA ----------------------------------
// Igual à tela "Clima" do Claude Design (Nebulosa), com ícones coloridos do tempo (sol, nuvem,
// chuva, garoa, tempestade, neve, neblina) desenhados a partir do código WMO da Open-Meteo.
static WxDay s_days[4];
static int s_ndays = 0, s_wcode = -1, s_tmax = 0, s_tmin = 0, s_pop = 0;
static volatile uint32_t s_wx_until = 0;         // mostra a tela Clima até esse instante
static volatile bool s_is_day = true;            // a Open-Meteo diz se é dia ou noite agora
static WxDetail s_wxd[5];                        // detalhe: hoje + os 4 dias dos cartões
static volatile int s_wxd_n = 0, s_wx_det = -1;  // dia aberto no detalhe (-1 = tela Clima)
static volatile bool s_wx_dirty = true;

static void icon_cloud(int cx, int cy, float s, uint32_t col) {
  uint16_t c = c565(col);
  spr.fillCircle(cx - (int)(s * 0.22f), cy + (int)(s * 0.02f), (int)(s * 0.20f), c);
  spr.fillCircle(cx + (int)(s * 0.04f), cy - (int)(s * 0.10f), (int)(s * 0.26f), c);
  spr.fillCircle(cx + (int)(s * 0.27f), cy + (int)(s * 0.04f), (int)(s * 0.18f), c);
  spr.fillRoundRect(cx - (int)(s * 0.42f), cy, (int)(s * 0.86f), (int)(s * 0.22f), (int)(s * 0.11f), c);
}
static void icon_sun(int cx, int cy, float s) {
  uint16_t c = c565(0xFFC94D);
  float r = s * 0.22f;
  for (int k = 0; k < 8; k++) {
    float a = k * 0.7854f, ca = cosf(a), sa = sinf(a);
    spr.drawWideLine(cx + ca * r * 1.45f, cy + sa * r * 1.45f, cx + ca * r * 2.0f, cy + sa * r * 2.0f, s * 0.03f + 0.5f, c);
  }
  spr.fillCircle(cx, cy, (int)r, c);
}
static void icon_moon(int cx, int cy, float s, uint32_t bg) {   // lua crescente (a "mordida" usa a cor do fundo)
  uint16_t c = c565(0xF2E6B8);
  int r = (int)(s * 0.30f);
  spr.fillCircle(cx, cy, r, c);
  spr.fillCircle(cx + (int)(r * 0.55f), cy - (int)(r * 0.40f), (int)(r * 0.85f), c565(bg));
  spr.fillCircle(cx - (int)(s * 0.30f), cy - (int)(s * 0.26f), 1, c);   // estrelinhas
  spr.fillCircle(cx + (int)(s * 0.34f), cy + (int)(s * 0.24f), 1, c);
}
static void draw_wx_icon(int cx, int cy, float s, int code, bool night = false, uint32_t bg = 0) {
  const uint32_t CLOUD = 0xE6E1F2, DARK = 0xA79BC2, DROP = 0x6FB8FF;
  if (night && code <= 1) { icon_moon(cx, cy, s, bg); return; }        // noite limpa: lua
  if (night && code == 2) {                                             // noite com nuvens: lua + nuvem
    icon_moon(cx - (int)(s * 0.14f), cy - (int)(s * 0.14f), s * 0.85f, bg);
    icon_cloud(cx + (int)(s * 0.06f), cy + (int)(s * 0.08f), s * 0.85f, CLOUD);
    return;
  }
  if (code <= 1) { icon_sun(cx, cy, s); return; }                       // céu limpo
  if (code == 2) { icon_sun(cx - (int)(s * 0.16f), cy - (int)(s * 0.16f), s * 0.8f); icon_cloud(cx + (int)(s * 0.06f), cy + (int)(s * 0.06f), s * 0.85f, CLOUD); return; }
  if (code == 45 || code == 48) {                                       // neblina
    icon_cloud(cx, cy - (int)(s * 0.12f), s * 0.8f, DARK);
    for (int k = 0; k < 2; k++)
      spr.fillRoundRect(cx - (int)(s * 0.38f), cy + (int)(s * (0.20f + 0.13f * k)), (int)(s * 0.76f), (int)(s * 0.06f) + 1, 1, c565(CLOUD));
    return;
  }
  bool storm = code >= 95, snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
  bool drizzle = code >= 51 && code <= 57, rain = (code >= 61 && code <= 67) || (code >= 80 && code <= 82);
  if (!storm && !snow && !drizzle && !rain) { icon_cloud(cx, cy, s, CLOUD); return; }  // nublado
  icon_cloud(cx, cy - (int)(s * 0.14f), s * 0.9f, storm ? DARK : CLOUD);
  int y0 = cy + (int)(s * 0.18f);
  if (storm) {
    uint16_t y = c565(0xFFC94D);
    spr.fillTriangle(cx + (int)(s * 0.04f), y0 - 2, cx - (int)(s * 0.12f), y0 + (int)(s * 0.18f), cx + (int)(s * 0.02f), y0 + (int)(s * 0.16f), y);
    spr.fillTriangle(cx + (int)(s * 0.02f), y0 + (int)(s * 0.13f), cx + (int)(s * 0.12f), y0 + (int)(s * 0.12f), cx - (int)(s * 0.06f), y0 + (int)(s * 0.36f), y);
    return;
  }
  int n = drizzle ? 3 : 3;
  for (int k = 0; k < n; k++) {
    int x = cx + (int)(s * (-0.24f + 0.24f * k));
    if (snow) spr.fillCircle(x, y0 + (int)(s * 0.12f) + (k & 1) * 3, (int)(s * 0.05f) + 1, c565(0xFFFFFF));
    else {
      float len = drizzle ? s * 0.10f : s * 0.22f;
      spr.drawWideLine(x, y0 + (k & 1) * 2, x - s * 0.06f, y0 + len + (k & 1) * 2, s * 0.025f + 0.5f, c565(DROP));
    }
  }
}

// =====================================================================================================
// REPOUSO (v3130): céu de dia / entardecer / noite, sol e lua no horário real (nascer e pôr do sol da
// Open-Meteo), clima em tempo real (nublado, chuva, tempestade) e o planeta com cara de Terra
// (continentes, oceano, nuvens, atmosfera e luzes das cidades à noite).
// O fundo (céu + nebulosas + halo + planeta) é refeito 4x por segundo num sprite da PSRAM; a cada quadro
// só copiamos esse fundo e desenhamos por cima o que se move (sol/lua, núcleo, avião, foguete, chuva...).
// =====================================================================================================
#define PL_X 160.0f
#define PL_Y 395.0f
#define PL_RX 380.0f
#define PL_RY 230.0f
#define PL_Y0 160
#define TEX_W 1024
#define TEX_H 384
struct PGeo { uint32_t idx; float u, v, z, lon; uint16_t row; uint8_t a, y; };
struct HGeo { uint32_t idx; uint8_t d; };            // d = distância até a borda (x10 px)
static PGeo* s_pg = nullptr; static int s_npg = 0;
static HGeo* s_hg = nullptr; static int s_nhg = 0;
struct PDyn { uint8_t lit, sh, rim, k2, term, fl; };   // fl bit0: borda com a cor do dia (senão azul da noite)
static PDyn* s_pd = nullptr;
static int16_t* s_plon = nullptr;                    // longitude na textura (x16), compacto para desenhar rápido
static uint8_t* s_prw = nullptr;                     // linha da textura
static uint16_t* s_pbufA = nullptr;                  // planeta pronto (cor 565 já invertida) — mostrado
static uint16_t* s_pbufB = nullptr;                  // planeta sendo calculado (mesmo ângulo em todo o globo)
static int16_t s_sx0[80], s_scnt[80];                // linhas do planeta: 1º x e quantos pixels (y = 160..239)
static int* s_edge = nullptr; static int s_nedge = 0; // pixels da borda (meio transparentes)
static int16_t s_rim[320];                           // 1ª linha dentro do planeta em cada coluna
static uint16_t* s_fb = nullptr;                     // buffer onde os "blend" desenham
static int s_hrow[241];                              // índice do 1º pixel do halo em cada linha
static int s_gy0 = 0, s_gy1 = 239;                   // faixa de linhas que glow() pode desenhar

static inline uint16_t bsw(uint16_t c) { return (uint16_t)((c >> 8) | (c << 8)); }
static inline float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }
static inline void pblend(int x, int y, uint16_t c, int a) {   // mistura a cor c (565) com alpha a/256
  if ((unsigned)x >= 320 || (unsigned)y >= 240 || a <= 0) return;
  uint16_t* p = s_fb + y * 320 + x;
  if (a >= 256) { *p = bsw(c); return; }
  uint16_t d = bsw(*p);
  int dr = d >> 11, dg = (d >> 5) & 63, db = d & 31;
  dr += (((int)(c >> 11) - dr) * a) >> 8;
  dg += (((int)((c >> 5) & 63) - dg) * a) >> 8;
  db += (((int)(c & 31) - db) * a) >> 8;
  *p = bsw((uint16_t)((dr << 11) | (dg << 5) | db));
}
static void glow(float cx, float cy, float rx, float ry, uint32_t col, float alpha, bool clip) {
  if (alpha <= 0.004f) return;
  uint16_t c = c565(col);
  int x0 = std::max(0, (int)(cx - rx)), x1 = std::min(319, (int)(cx + rx)), y0 = std::max(s_gy0, (int)(cy - ry)), y1 = std::min(s_gy1, (int)(cy + ry));
  for (int y = y0; y <= y1; y++) {
    float dy = (y + 0.5f - cy) / ry; dy *= dy;
    if (dy >= 1) continue;
    for (int x = x0; x <= x1; x++) {
      if (clip && y >= s_rim[x]) continue;
      float dx = (x + 0.5f - cx) / rx, dd = dx * dx + dy;
      if (dd >= 1) continue;
      float f = 1 - sqrtf(dd);
      pblend(x, y, c, (int)(alpha * f * f * 256));
    }
  }
}
static void disc(float cx, float cy, float r, uint32_t col, float alpha, bool clip) {
  if (alpha <= 0.004f || r <= 0) return;
  uint16_t c = c565(col);
  int x0 = std::max(0, (int)floorf(cx - r - 1)), x1 = std::min(319, (int)ceilf(cx + r + 1));
  int y0 = std::max(0, (int)floorf(cy - r - 1)), y1 = std::min(239, (int)ceilf(cy + r + 1));
  for (int y = y0; y <= y1; y++)
    for (int x = x0; x <= x1; x++) {
      if (clip && y >= s_rim[x]) continue;
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy, aa = r + 0.5f - sqrtf(dx * dx + dy * dy);
      if (aa <= 0) continue;
      pblend(x, y, c, (int)(alpha * (aa > 1 ? 1 : aa) * 256));
    }
}

// ------------------------- geometria do planeta (uma vez) -------------------------
static void planet_geo_init() {
  const float AL = -1.1f, cA = cosf(AL), sA = sinf(AL);
  for (int x = 0; x < 320; x++) {
    float u = (x + 0.5f - PL_X) / PL_RX, q = 1 - u * u;
    s_rim[x] = (int16_t)ceilf(PL_Y - PL_RY * sqrtf(q > 0 ? q : 0) - 0.5f);
  }
  s_pg = (PGeo*)ps_malloc(sizeof(PGeo) * 25000);
  s_hg = (HGeo*)ps_malloc(sizeof(HGeo) * 9000);
  if (!s_pg || !s_hg) { Serial.println("[TELA] Sem memória para o planeta."); return; }
  for (int y = 120; y < 240; y++)
    for (int x = 0; x < 320; x++) {
      float u = (x + 0.5f - PL_X) / PL_RX, v = (y + 0.5f - PL_Y) / PL_RY, r2 = u * u + v * v;
      if (r2 > 1.0f) {                               // fora do planeta: halo da atmosfera
        float e = sqrtf(r2), gr = sqrtf((u / PL_RX) * (u / PL_RX) + (v / PL_RY) * (v / PL_RY)) / e, d = (e - 1) / gr;
        if (d <= 22 && s_nhg < 9000) { s_hg[s_nhg].idx = y * 320 + x; s_hg[s_nhg].d = (uint8_t)(d * 10); s_nhg++; }
        continue;
      }
      if (y < PL_Y0 || s_npg >= 25000) continue;
      float r = sqrtf(r2), z = sqrtf(1 - r2);
      float py = v * cA - z * sA, pz = -v * sA + z * cA;
      py = py < -1 ? -1 : (py > 1 ? 1 : py);
      float lat = asinf(py), lon = atan2f(u, pz);
      int row = (int)lroundf((lat + PI / 2) / PI * (TEX_H - 1));
      PGeo& p = s_pg[s_npg++];
      p.idx = y * 320 + x; p.u = u; p.v = v; p.z = z; p.lon = lon / (2 * PI) * TEX_W; p.row = row; p.y = y;
      float a = (1 - r) * PL_RY * 1.2f;
      p.a = a >= 1 ? 255 : (uint8_t)(a * 255);
      row -= PT_ROW0;
      p.row = row < 0 ? 0 : (row >= PT_ROWS ? PT_ROWS - 1 : row);
    }
  int n1 = s_npg > 0 ? s_npg : 1;
  s_pd = (PDyn*)ps_malloc(sizeof(PDyn) * n1);
  s_plon = (int16_t*)ps_malloc(sizeof(int16_t) * n1);
  s_prw = (uint8_t*)ps_malloc(n1);
  s_pbufA = (uint16_t*)ps_malloc(sizeof(uint16_t) * n1);
  s_pbufB = (uint16_t*)ps_malloc(sizeof(uint16_t) * n1);
  if (!s_pd || !s_plon || !s_prw || !s_pbufA || !s_pbufB) { Serial.println("[TELA] Sem memória para o planeta."); s_npg = 0; return; }
  for (int y = 0; y < 80; y++) { s_sx0[y] = 0; s_scnt[y] = 0; }
  for (int i = 0; i < s_npg; i++) {
    const PGeo& p = s_pg[i];
    s_plon[i] = (int16_t)lroundf(p.lon * 16);
    s_prw[i] = (uint8_t)p.row;
    int yy = p.y - PL_Y0;
    if (s_scnt[yy] == 0) s_sx0[yy] = p.idx % 320;
    s_scnt[yy]++;
    s_pbufA[i] = 0;
    if (p.a != 255) s_nedge++;
  }
  s_edge = (int*)ps_malloc(sizeof(int) * (s_nedge > 0 ? s_nedge : 1));
  if (!s_edge) s_nedge = 0;
  for (int i = 0, k = 0; i < s_npg && s_edge; i++) if (s_pg[i].a != 255) s_edge[k++] = i;
  for (int y = 0, i = 0; y <= 240; y++) { while (i < s_nhg && (int)(s_hg[i].idx / 320) < y) i++; s_hrow[y] = i; }
}

// ------------------------- textura da Terra -------------------------
// Fica pronta na flash (planet_tex.h, gerada no PC): nenhuma memória extra nem espera ao ligar.
// ------------------------- estado: hora do dia e clima -------------------------
// Demo do clima (tocar na hora): passa por limpo -> parcial -> nublado -> garoa -> chuva -> tempestade -> limpo.
static uint32_t s_demo_t0 = 0;
#define DEMO_STEP_MS 8000
static const int DEMO_CODE[] = {0, 2, 3, 53, 63, 95, 0};
static const char* const DEMO_NOME[] = {"céu limpo", "parcialmente nublado", "nublado", "garoa", "chuva", "tempestade", "céu limpo"};
#define DEMO_N 7
static int demo_stage() {
  if (!s_demo_t0) return -1;
  uint32_t e = millis() - s_demo_t0;
  int i = e / DEMO_STEP_MS;
  if (i >= DEMO_N) { s_demo_t0 = 0; return -1; }
  return i;
}
static int wcode_now() { int i = demo_stage(); return i >= 0 ? DEMO_CODE[i] : s_wcode; }
struct IdleSt { float hr, D, G, u, ov, cth, nv, lit, dk, rain; bool isDay, dawn; int W; };   // dk: céu fechado (chuva/temporal); rain: quanto de chuva (0..1)
static float parse_hm(const char* s, float def) {
  if (!s || strlen(s) < 5 || s[2] != ':') return def;
  int h = atoi(s), m = atoi(s + 3);
  if (h < 0 || h > 23 || m < 0 || m > 59) return def;
  return h + m / 60.0f;
}
static IdleSt idle_state(const struct tm* t, bool have) {
  IdleSt s;
  float hr = have ? t->tm_hour + t->tm_min / 60.0f + t->tm_sec / 3600.0f : 12;
  float RISE = 6.0f, SET = 19.5f;
  if (s_wxd_n > 0) { RISE = parse_hm(s_wxd[0].nasce, 6.0f); SET = parse_hm(s_wxd[0].poe, 19.5f); }
  if (SET <= RISE + 1) { RISE = 6.0f; SET = 19.5f; }
  s.hr = hr;
  s.isDay = hr >= RISE && hr < SET;
  if (s.isDay) s.u = (hr - RISE) / (SET - RISE);
  else { float n = 24 - SET + RISE; s.u = (hr >= SET ? hr - SET : hr + 24 - SET) / n; }
  float toEdge = s.isDay ? fminf(hr - RISE, SET - hr)
                         : fminf(fminf(fabsf(hr - SET), fabsf(hr - RISE)), fminf(fabsf(hr + 24 - SET), fabsf(RISE + 24 - hr)));
  s.D = s.isDay ? fminf(1, toEdge / 1.1f) : 0;
  s.G = s.isDay ? fmaxf(0, 1 - toEdge / 1.6f) : fmaxf(0, 1 - toEdge / 0.6f) * 0.8f;
  s.dawn = hr < 12;
  int c = wcode_now();
  s.W = 0; s.ov = 0; s.cth = 0.585f;
  if (c == 2) { s.ov = 0.15f; s.cth = 0.555f; }                                  // parcialmente nublado
  else if (c == 3 || c == 45 || c == 48) { s.W = 1; s.ov = 0.58f; s.cth = 0.50f; }  // nublado / neblina (céu bem mais cinza, sol fraco)
  else if (c >= 95) { s.W = 3; s.ov = 0.85f; s.cth = 0.41f; }                      // tempestade
  else if (c >= 51) { s.W = 2; s.ov = 0.7f; s.cth = 0.45f; }                       // garoa, chuva, neve, pancadas
  s.dk = s.W == 3 ? 1.0f : (s.W == 2 ? 0.45f : 0.0f);
  s.rain = s.W >= 2 ? 1.0f : 0.0f;
  s.nv = fmaxf(0, 1 - s.D - s.G * 0.6f) * (1 - s.ov);
  s.lit = fmaxf(s.D, s.G);
  return s;
}

// ------------------------- fundo: céu + nebulosas + halo + planeta -------------------------
static void idle_sky_colors(const IdleSt& s) {         // cor do céu em cada linha (s_sky)
  const float D = s.D, G = s.G;
  uint32_t gTop = s.dawn ? 0x3B4E9A : 0x2B2F7A, gMid = s.dawn ? 0xE98BB0 : 0xD9608E, gBot = s.dawn ? 0xFFC58A : 0xFF9A4A;
  uint32_t top = mix(P.bg0, 0x2F7BD8, D), mid = mix(mix(P.bg0, P.bg1, 0.5f), 0x5FA8E8, D), bot = mix(P.bg1, 0xA8DAF7, D);
  top = mix(top, gTop, G * 0.8f); mid = mix(mid, gMid, G * 0.9f); bot = mix(bot, gBot, G);
  bool dayGrey = D > 0.3f;
  uint32_t gt = dayGrey ? mix(0x5E6F86, 0x2E3542, s.dk) : mix(0x14141E, 0x0C0C12, s.dk);   // chuva/temporal: cinza-chumbo
  uint32_t gm = dayGrey ? mix(0x7F93A8, 0x434C5A, s.dk) : mix(0x1E1E2C, 0x15151E, s.dk);
  uint32_t gb = dayGrey ? mix(0xA9B9C8, 0x66717E, s.dk) : mix(0x2A2A3A, 0x1E1E28, s.dk);
  top = mix(top, gt, s.ov); mid = mix(mid, gm, s.ov); bot = mix(bot, gb, s.ov);
  for (int y = 0; y < 240; y++) {
    float f = y / 175.0f;
    s_sky[y] = f >= 1 ? bot : (f < 0.55f ? mix(top, mid, f / 0.55f) : mix(mid, bot, (f - 0.55f) / 0.45f));
  }
}
// Fundo do repouso nas linhas y0..y1: céu, nebulosas e halo da atmosfera (o planeta vai por cima a cada quadro)
static void idle_bg_rows(const IdleSt& s, int y0, int y1) {
  if (!bgIdle.getBuffer()) return;
  s_fb = (uint16_t*)bgIdle.getBuffer();
  const float G = s.G;
  for (int y = y0; y <= y1; y++) {
    uint16_t c = bsw(c565(s_sky[y]));
    uint16_t* row = s_fb + y * 320;
    for (int x = 0; x < 320; x++) row[x] = c;
  }
  s_gy0 = y0; s_gy1 = y1;
  if (s.nv > 0.02f) {                                   // nebulosas da noite
    glow(58, 46, 70, 48, P.c3, 0.16f * s.nv, false);
    glow(250, 70, 54, 36, P.c2, 0.12f * s.nv, false);
  }
  // halo da atmosfera em volta do planeta
  uint32_t atm = (s.isDay || G > 0.1f) ? mix(0x7CC4FF, 0xFF9A5A, G) : 0x3F7BEA;
  float ha = (0.35f + 0.65f * fmaxf(s.lit, 0.5f)) * (1 - s.ov * 0.5f);
  uint16_t ac = c565(atm), rc = c565(mix(0xCFEAFF, 0xFFD2A8, G));
  // tabela pela distância (antes: 10 contas por pixel do halo, ~9000 pixels): o céu inteiro sai num quadro só
  static int16_t aLUT[256], rLUT[256]; static float ha_lut = -1;
  if (fabsf(ha - ha_lut) > 0.002f) {
    ha_lut = ha;
    for (int di = 0; di < 256; di++) {
      float d = di / 10.0f, keep = 1;
      for (int k = 1; k <= 10; k++) if (k * 2.2f >= d) keep *= 1 - 0.045f * ha * (11 - k) / 10.0f * 1.6f;
      aLUT[di] = (int16_t)((1 - keep) * 256);
      rLUT[di] = d < 1.0f ? (int16_t)(0.75f * ha * (1 - d) * 256) : 0;
    }
  }
  for (int i = s_hrow[y0]; i < s_hrow[y1 + 1]; i++) {
    int di = s_hg[i].d;
    int x = s_hg[i].idx % 320, y = s_hg[i].idx / 320;
    pblend(x, y, ac, aLUT[di]);
    if (rLUT[di]) pblend(x, y, rc, rLUT[di]);
  }
  s_gy0 = 0; s_gy1 = 239;
}
// Planeta desenhado INTEIRO a cada quadro (rotação lisa, com meio-termo entre os pixels da textura).
// O que muda devagar (luz do sol, sombra, atmosfera na borda) fica pronto em s_pd e é refeito 1x por segundo;
// por quadro só lemos a textura e misturamos tudo em contas inteiras.
static uint8_t s_caLUT[256];                            // nuvem (0-255) -> cobertura, conforme o tempo
static int s_cr, s_cg, s_cb, s_atC[3];                  // cor das nuvens e da atmosfera (dia/entardecer)
static const int s_atN[3] = {63, 123, 234};             // atmosfera à noite
static int8_t s_sin8[256];
static void idle_planet_clouds(const IdleSt& s) {      // só cor e cobertura das nuvens (barato): todo quadro na troca de clima
  float grey = s.ov * 0.55f;
  s_cr = (int)(240 - grey * 72); s_cg = (int)(243 - grey * 70); s_cb = (int)(250 - grey * 62);
  for (int k = 0; k < 256; k++) { float ca = clamp01((k / 255.0f - s.cth) / 0.12f); s_caLUT[k] = (uint8_t)(ca * ca * (3 - 2 * ca) * 255); }
}
static void idle_planet_prep(const IdleSt& s, int i0 = 0, int i1 = 1 << 30) {   // luz, sombra e borda (em pedaços: sem engasgo)
  if (!s_pd) return;
  static bool sin_ok = false;
  if (!sin_ok) { for (int k = 0; k < 256; k++) s_sin8[k] = (int8_t)lroundf(127 * sinf(k * 2 * PI / 256)); sin_ok = true; }
  const float G = s.G;
  float sunAmt = s.isDay ? 1 : fminf(1, G) * 0.45f, Gc = fminf(1, G);
  float Lx = -0.3f * (1 - Gc) - 0.92f * Gc, Ly = -0.6f * (1 - Gc) - 0.2f * Gc, Lz = 0.74f * (1 - Gc) - 0.32f * Gc;
  float ln = sqrtf(Lx * Lx + Ly * Ly + Lz * Lz); Lx /= ln; Ly /= ln; Lz /= ln;
  float grey = s.ov * 0.55f;
  s_cr = (int)(240 - grey * 72); s_cg = (int)(243 - grey * 70); s_cb = (int)(250 - grey * 62);
  bool lit_atm = s.isDay || Gc > 0.1f;
  const float atD[3] = {124, 196, 255}, atG[3] = {255, 154, 90};
  for (int k = 0; k < 3; k++) s_atC[k] = lit_atm ? (int)(atD[k] + (atG[k] - atD[k]) * Gc) : s_atN[k];
  for (int k = 0; k < 256; k++) { float ca = clamp01((k / 255.0f - s.cth) / 0.12f); s_caLUT[k] = (uint8_t)(ca * ca * (3 - 2 * ca) * 255); }
  if (i1 > s_npg) i1 = s_npg;
  for (int i = i0; i < i1; i++) {
    const PGeo& p = s_pg[i];
    PDyn& d = s_pd[i];
    float dot = p.u * Lx + p.v * Ly + p.z * Lz;
    float lit = clamp01(dot * 2.4f + 0.12f) * sunAmt;
    d.lit = (uint8_t)(lit * 255);
    d.sh = (uint8_t)((0.45f + 0.55f * fminf(1, p.z * 2.2f)) * 255);
    d.term = Gc > 0.05f ? (uint8_t)(fmaxf(0, 1 - fabsf(dot * 2.4f + 0.12f - 0.25f) / 0.35f) * Gc * 0.8f * 255) : 0;
    float rim = 1 - p.z / 0.32f;
    d.rim = rim > 0 ? (uint8_t)(fmaxf(lit, 0.45f) * rim * rim * 0.85f * 255) : 0;
    d.k2 = p.y > 194 ? (uint8_t)((1 - 0.42f * fminf(1, (p.y - 194) / 40.0f)) * 255) : 255;
    d.fl = lit > 0.05f ? 1 : 0;
  }
}
static inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
// Calcula os pixels i0..i1 do planeta no buffer escondido (B), todos no mesmo ângulo "rot".
static void idle_planet_calc(int i0, int i1, float rot, int tph) {
  if (i1 > s_npg) i1 = s_npg;
  const int rot16 = (int)(rot * 16);
  for (int i = i0; i < i1; i++) {
    const PDyn& d = s_pd[i];
    int t16 = s_plon[i] + rot16;                          // posição na textura (x16)
    int i0x = t16 >> 4, fr = (t16 & 15) << 4;
    uint32_t base = (uint32_t)s_prw[i] * PT_W, ia = base + (i0x & (PT_W - 1));
    uint32_t wa = PLANET_TEX[ia], wb = PLANET_TEX[base + ((i0x + 1) & (PT_W - 1))];
    int ra = (wa >> 27) << 3, ga = ((wa >> 21) & 63) << 2, ba = ((wa >> 16) & 31) << 3;
    int rb = (wb >> 27) << 3, gb = ((wb >> 21) & 63) << 2, bb = ((wb >> 16) & 31) << 3;
    int r = ra + (((rb - ra) * fr) >> 8), g = ga + (((gb - ga) * fr) >> 8), b = ba + (((bb - ba) * fr) >> 8);
    int cla = (wa >> 8) & 255, clb = (wb >> 8) & 255;
    int ca = s_caLUT[cla + (((clb - cla) * fr) >> 8)];
    bool land = (fr < 128 ? wa : wb) & 1;
    uint32_t spk = (ia * 2654435761u) >> 24;
    int cs = 220 + ((((spk * 37u) & 255) * 36) >> 8);    // 0,86..1,0 (x256)
    r += ((((s_cr * cs) >> 8) - r) * ca) >> 8;
    g += ((((s_cg * cs) >> 8) - g) * ca) >> 8;
    b += ((((s_cb * cs) >> 8) - b) * ca) >> 8;
    r = (r * d.sh) >> 8; g = (g * d.sh) >> 8; b = (b * d.sh) >> 8;
    int nr = (land ? 10 : 4) + ((16 * ca) >> 8), ng = (land ? 13 : 8) + ((18 * ca) >> 8), nb = (land ? 20 : 18) + ((28 * ca) >> 8);
    int R = nr + (((r - nr) * d.lit) >> 8), Gg = ng + (((g - ng) * d.lit) >> 8), B = nb + (((b - nb) * d.lit) >> 8);
    if (d.term) { R += (110 * d.term) >> 8; Gg += (40 * d.term) >> 8; B -= (10 * d.term) >> 8; }
    if (land && d.lit < 250) {                          // luzes das cidades (somem com a luz do dia e sob nuvens)
      int city = ((wa >> 2) & 63) << 2;
      if (city > 128) {                                 // mais pontos de luz: ~43% da terra (antes > 140, ~18%)
        int li = city >= 179 ? 255 : (city - 128) * 5;
        if (wa & 2) li = (li * 140) >> 8;                // desertos: menos luz (antes 90)
        li = (li * (255 - d.lit)) >> 8;
        li = (li * (255 - ((ca * 205) >> 8))) >> 8;
        li = (li * (179 + ((77 * s_sin8[(tph + spk * 6) & 255]) >> 7))) >> 8;
        int k = spk > 140 ? 410 : 179;                    // 1,6 ou 0,7 (x256)
        R += (255 * li * k) >> 16; Gg += (170 * li * k) >> 16; B += (70 * li * k) >> 16;
      }
    }
    if (d.rim) {
      const int* a2 = d.fl ? s_atC : s_atN;
      R += ((a2[0] - R) * d.rim) >> 8; Gg += ((a2[1] - Gg) * d.rim) >> 8; B += ((a2[2] - B) * d.rim) >> 8;
    }
    if (d.k2 != 255) { R = (R * d.k2) >> 8; Gg = (Gg * d.k2) >> 8; B = (B * d.k2) >> 8; }
    R = clamp255(R); Gg = clamp255(Gg); B = clamp255(B);
    int y = (77 * R + 150 * Gg + 29 * B) >> 8;           // mesmas cores vivas do c565 (saturação 1,35)
    R = clamp255(y + (((R - y) * 346) >> 8)); Gg = clamp255(y + (((Gg - y) * 346) >> 8)); B = clamp255(y + (((B - y) * 346) >> 8));
    s_pbufB[i] = bsw((uint16_t)(((R & 0xF8) << 8) | ((Gg & 0xFC) << 3) | (B >> 3)));
  }
}
// Um pedaço do cálculo por quadro; quando o globo inteiro fica pronto, troca os buffers (nunca mostra metade).
#define PL_PASSES 3
static void idle_planet_step(bool full) {
  if (!s_npg) return;
  static int cur = 0;
  static float rot = 0;
  static int tph = 0;
  if (cur == 0 || full) {
    uint32_t ms = millis();                             // 1 volta completa a cada ~4,7 min
    rot = (ms % 279253u) * ((float)PT_W / 279253.0f);
    tph = (int)((ms % 2513274u) * 0.10186f);
    cur = 0;
  }
  int n = full ? s_npg : s_npg / PL_PASSES + 1;
  idle_planet_calc(cur, cur + n, rot, tph);
  cur += n;
  if (cur >= s_npg) { uint16_t* t = s_pbufA; s_pbufA = s_pbufB; s_pbufB = t; cur = 0; }
}
static void idle_planet_copy() {                        // planeta pronto -> quadro (linha a linha; borda suavizada)
  if (!s_npg) return;
  int i = 0;
  for (int yy = 0; yy < 80; yy++) {
    int n = s_scnt[yy];
    if (!n) continue;
    int y = yy + PL_Y0, x0 = s_sx0[yy];
    memcpy(s_fb + y * 320 + x0, s_pbufA + i, n * 2);
    i += n;
  }
  for (int e = 0; e < s_nedge; e++) {                   // borda (poucos pixels): mistura com o céu atrás
    int k = s_edge[e];
    const PGeo& p = s_pg[k];
    uint32_t idx = p.idx;
    uint16_t bgc = ((uint16_t*)bgIdle.getBuffer())[idx];
    s_fb[idx] = bgc;
    pblend(idx % 320, idx / 320, bsw(s_pbufA[k]), p.a);
  }
}

// ------------------------- sol, lua, avião, foguete -------------------------
static void draw_sun(float x, float y, float G, float dim) {
  uint32_t core = mix(0xFFF8E1, 0xFFD9A0, G), mid = mix(0xFFE27A, 0xFF9A3C, G), edge = mix(0xFFC23A, 0xFF6A2B, G);
  glow(x, y, 43, 43, mid, 0.6f * dim, true);
  disc(x, y, 11, edge, dim, true);
  disc(x, y, 9.6f, mid, dim, true);
  disc(x, y, 7.4f, core, dim, true);
  disc(x, y, 4.2f, 0xFFFFFF, dim, true);
}
static void draw_moon(float x, float y, float dim) {
  const float R = 11;
  static const float CR[5][3] = {{-3, -3, 4.2f}, {3.5f, 1, 3.2f}, {-1, 4.5f, 2.6f}, {5, -5, 1.8f}, {-6, 2, 1.5f}};
  glow(x, y, R + 16, R + 16, 0xDCE4F5, 0.3f * dim, true);
  for (int py = (int)(y - R - 1); py <= (int)(y + R + 1); py++)
    for (int px = (int)(x - R - 1); px <= (int)(x + R + 1); px++) {
      if ((unsigned)px >= 320 || (unsigned)py >= 240 || py >= s_rim[px]) continue;
      float dx = px + 0.5f - x, dy = py + 0.5f - y, aa = R + 0.5f - sqrtf(dx * dx + dy * dy);
      if (aa <= 0) continue;
      uint32_t col = 0xE9E6DA;
      for (int k = 0; k < 5; k++) { float ex = dx - CR[k][0], ey = dy - CR[k][1]; if (ex * ex + ey * ey < CR[k][2] * CR[k][2]) { col = 0xBDB8A8; break; } }
      float s1x = dx - R * 0.95f, s1y = dy + 1, s2x = dx - R * 0.7f, rr = (R * 1.05f) * (R * 1.05f);
      if (s1x * s1x + s1y * s1y < rr) col = mix(col, 0x0C0E1E, 0.82f);
      else if (s2x * s2x + s1y * s1y < rr) col = mix(col, 0x0C0E1E, 0.35f);
      pblend(px, py, c565(col), (int)(dim * (aa > 1 ? 1 : aa) * 256));
    }
}
static inline uint16_t over_sky(int y, uint32_t col, float a) { return c565(mix(s_sky[y < 0 ? 0 : (y > 239 ? 239 : y)], col, a)); }
[[maybe_unused]] static void draw_plane(float x, float y, float a, float t) {
  uint16_t w = over_sky((int)y, 0xFFFFFF, a);
  spr.fillEllipse((int)x, (int)y, 8, 2, w);
  spr.fillTriangle(x + 1, y, x - 3, y - 6, x - 5.5f, y - 6, w); spr.fillTriangle(x + 1, y, x - 2.5f, y, x - 5.5f, y - 6, w);
  spr.fillTriangle(x + 1, y, x - 3, y + 5, x - 5.5f, y + 5, w); spr.fillTriangle(x + 1, y, x - 2.5f, y, x - 5.5f, y + 5, w);
  if (((int)(t / 8)) % 2 == 0) spr.fillCircle((int)(x - 4.5f), (int)(y - 6), 1, over_sky((int)y, 0xFF5A5A, a));
}
[[maybe_unused]] static void draw_rocket(float x, float y, float ang, float t, float a) {
  float ca = cosf(ang), sa = sinf(ang);
  auto X = [&](float lx, float ly) { return x + lx * ca - ly * sa; };
  auto Y = [&](float lx, float ly) { return y + lx * sa + ly * ca; };
  auto tri = [&](float ax, float ay, float bx, float by, float cx, float cy, uint16_t c) {
    spr.fillTriangle((int)lroundf(X(ax, ay)), (int)lroundf(Y(ax, ay)), (int)lroundf(X(bx, by)), (int)lroundf(Y(bx, by)),
                     (int)lroundf(X(cx, cy)), (int)lroundf(Y(cx, cy)), c);
  };
  int yi = (int)y;
  float fl = 5 + 2.2f * sinf(t * 1.7f) + 1.2f * sinf(t * 3.1f);
  glow(X(-9 - fl * 0.5f, 0), Y(-9 - fl * 0.5f, 0), fl * 0.9f + 2, 5, 0xFF8C3C, 0.45f * a, true);
  tri(-6, -2.2f, -7 - fl, 0, -6, 2.2f, over_sky(yi, 0xFF8A3C, a));
  tri(-6, -1.2f, -6.5f - fl * 0.55f, 0, -6, 1.2f, over_sky(yi, 0xFFE08A, a));
  uint16_t red = over_sky(yi, 0xE0475B, a), body = over_sky(yi, 0xE6EAF2, a);
  tri(-3, -2.6f, -7, -5.5f, -6.5f, -2.2f, red);
  tri(-3, 2.6f, -7, 5.5f, -6.5f, 2.2f, red);
  tri(-6, -2.6f, 4, -2.6f, 4, 2.6f, body); tri(-6, -2.6f, 4, 2.6f, -6, 2.6f, body);
  tri(4, -2.6f, 11, 0, 4, 2.6f, body);
  tri(6, -2.2f, 11, 0, 6, 2.2f, red);
  spr.fillCircle((int)lroundf(X(1.5f, 0)), (int)lroundf(Y(1.5f, 0)), 1, over_sky(yi, 0x5FB6FF, a));
}

// ------------------------- núcleo: dia/entardecer e noite (Andrômeda) -------------------------
static void orb_day(float t, float G, float A) {
  if (A <= 0.01f) return;
  const float cx = 160, cy = 88, rot = -12.0f * PI / 180.0f, cr = cosf(rot), sr = sinf(rot);
  uint16_t oc = c565(mix(0xFFFFFF, 0xFFC48A, G));
  for (int i = 0; i < 72; i++) {
    float u = i * 2 * PI / 72, ox = cosf(u) * 78, oy = sinf(u) * 20;
    pblend((int)(cx + ox * cr - oy * sr), (int)(cy + ox * sr + oy * cr), oc, (int)(0.55f * A * 256));
  }
  float a = t * 0.05f, ox = cosf(a) * 78, oy = sinf(a) * 20;
  float x = cx + ox * cr - oy * sr, y = cy + ox * sr + oy * cr;
  bool front = sinf(a) > 0;
  uint32_t sc = mix(0xFFFFFF, 0xFFE2B8, G);
  if (!front) disc(x, y, 3, sc, 0.6f * A, false);
  float r = 17 + (0.5f + 0.5f * sinf(t * 0.06f)) * 3;
  uint32_t halo = mix(0xFFFFFF, 0xFFB08A, G);
  disc(cx, cy, r * 1.5f, halo, 0.18f * A, false);
  disc(cx, cy, r * 1.1f, halo, 0.28f * A, false);
  uint32_t c1 = mix(0xDDF1FF, 0xFFE0C8, G), c2 = mix(0x7CC0F0, 0xFF8A6A, G);
  for (int py = (int)(cy - r - 1); py <= (int)(cy + r + 1); py++)
    for (int px = (int)(cx - r - 1); px <= (int)(cx + r + 1); px++) {
      float dx = px + 0.5f - cx, dy = py + 0.5f - cy, aa = r + 0.5f - sqrtf(dx * dx + dy * dy);
      if (aa <= 0) continue;
      float hx = px + 0.5f - 154, hy = py + 0.5f - 82, tg = clamp01(sqrtf(hx * hx + hy * hy) / (r + 6));
      uint32_t col = tg < 0.5f ? mix(0xFFFFFF, c1, tg * 2) : mix(c1, c2, (tg - 0.5f) * 2);
      pblend(px, py, c565(col), (int)(A * (aa > 1 ? 1 : aa) * 256));
    }
  for (int py = 77; py <= 83; py++)                    // reflexo
    for (int px = 148; px <= 158; px++) {
      float ex = (px + 0.5f - 153) / 5.0f, ey = (py + 0.5f - 80) / 3.0f;
      if (ex * ex + ey * ey < 1) pblend(px, py, 0xFFFF, (int)(0.9f * A * 256));
    }
  if (front) disc(x, y, 4, sc, A, false);
}
static void orb_night(float t, float N) {
  if (N <= 0.01f) return;
  const float cx = 160, cy = 88;
  struct O { float rx, ry, cr, sr; };
  const O A = {84, 24, cosf(-12.0f * PI / 180), sinf(-12.0f * PI / 180)}, B = {66, 32, cosf(22.0f * PI / 180), sinf(22.0f * PI / 180)};
  auto pt = [&](const O& o, float ang, float& x, float& y) {
    float ox = cosf(ang) * o.rx, oy = sinf(ang) * o.ry;
    x = cx + ox * o.cr - oy * o.sr; y = cy + ox * o.sr + oy * o.cr;
    return sinf(ang) > 0;
  };
  glow(cx, cy, 52, 52, P.c1, 0.42f * N, false);
  uint16_t ca = c565(mix(P.c1, 0xFFFFFF, 0.5f)), cb = c565(P.c3);
  float x, y;
  for (int i = 0; i < 90; i++) { pt(A, i * 2 * PI / 90, x, y); pblend((int)x, (int)y, ca, (int)(0.55f * N * 256)); }
  (void)cb; (void)B;                               // (órbita e bolinha verde removidas a pedido: fica só a rosa)
  float aP = t * 0.035f, px, py;
  bool fP = pt(A, aP, px, py);
  auto pink = [&]() {
    for (int k = 14; k >= 1; k--) { float qx, qy; pt(A, aP - k * 0.04f, qx, qy); disc(qx, qy, 3.6f * (1 - k / 17.0f), P.c2, 0.5f * (1 - k / 15.0f) * N, false); }
    disc(px, py, 6.5f, P.c2, 0.25f * N, false);
    disc(px, py, 4, P.c2, N, false);
    disc(px - 1, py - 1, 1.5f, mix(P.c2, 0xFFFFFF, 0.7f), N, false);
  };
  if (!fP) pink();
  float r = 19 + (0.5f + 0.5f * sinf(t * 0.06f)) * 2.5f;
  disc(cx, cy, r * 1.45f, P.c1, 0.22f * N, false);
  disc(cx, cy, r * 1.18f, mix(P.c1, 0xFFFFFF, 0.12f), 0.35f * N, false);
  uint32_t k1 = mix(P.c1, 0xFFFFFF, 0.9f), k2 = mix(P.c1, 0xFFFFFF, 0.5f);
  for (int yy = (int)(cy - r - 1); yy <= (int)(cy + r + 1); yy++)
    for (int xx = (int)(cx - r - 1); xx <= (int)(cx + r + 1); xx++) {
      float dx = xx + 0.5f - cx, dy = yy + 0.5f - cy, d = sqrtf(dx * dx + dy * dy), aa = r + 0.5f - d;
      if (aa <= 0) continue;
      float tg = clamp01(d / r);
      uint32_t col = tg < 0.35f ? mix(0xFFFFFF, k1, tg / 0.35f) : (tg < 0.7f ? mix(k1, k2, (tg - 0.35f) / 0.35f) : mix(k2, P.c1, (tg - 0.7f) / 0.3f));
      pblend(xx, yy, c565(col), (int)(N * (aa > 1 ? 1 : aa) * 256));
    }
  if (fP) pink();
}

// ------------------------- chuva -------------------------
#define N_DROPS 70
static float s_dx[N_DROPS], s_dy[N_DROPS], s_ds[N_DROPS];
static bool s_drops_init = false;


static uint32_t s_rseed = 99;
static float rrnd() { s_rseed = s_rseed * 1103515245u + 12345u; return (s_rseed >> 8) / 16777216.0f; }
static void draw_ag_line(int x, int y, int maxw);
static bool ag_has_line();
static bool s_trans = false;                          // clima mudando: céu e planeta refeitos mais rápido
static bool s_idle_fast = false;                      // chuva na tela ou clima mudando: 30 quadros/s (senão 20)
static void screen_idle() {
  struct tm t;
  bool have = getLocalTime(&t, 0);
  IdleSt st = idle_state(&t, have);
  {                                                     // troca de clima suave (~4 s), sem pulo nem engasgo
    static float ov = -1, cth, dk, rain;
    if (ov < 0) { ov = st.ov; cth = st.cth; dk = st.dk; rain = st.rain; }
    static uint32_t tl = 0; uint32_t nw = millis();
    float dtm = tl ? (float)(nw - tl) : 33.0f; tl = nw; if (dtm > 200) dtm = 200;
    const float a = 1.0f - expf(-dtm / 1300.0f);         // pelo tempo real (~4 s), igual com 20 ou 30 quadros/s
    ov += (st.ov - ov) * a; cth += (st.cth - cth) * a; dk += (st.dk - dk) * a; rain += (st.rain - rain) * a;
    s_trans = fabsf(st.ov - ov) > 0.01f || fabsf(st.dk - dk) > 0.01f || fabsf(st.cth - cth) > 0.003f;
    st.ov = ov; st.cth = cth; st.dk = dk; st.rain = rain;
    st.nv = fmaxf(0, 1 - st.D - st.G * 0.6f) * (1 - st.ov);
    s_idle_fast = s_trans || st.rain > 0.02f;
  }
  // relâmpago: raro e curto (um raio desenhado, não a tela inteira piscando)
  static uint32_t s_bolt_at = 0, s_bolt_next = 0; static int s_bolt_x = 160;
  bool flash = false;
  if (st.W == 3 && st.dk > 0.8f) {
    uint32_t now = millis();
    if (!s_bolt_next) s_bolt_next = now + 4000;
    if (now >= s_bolt_next) { s_bolt_at = now; s_bolt_next = now + 6000 + (esp_random() % 9000); s_bolt_x = 40 + esp_random() % 240; }
    flash = now - s_bolt_at < 160;
  }
  idle_sky_colors(st);
  // O fundo é refeito aos poucos: 24 linhas de céu e ~1/10 do planeta por quadro (sem engasgar a animação)
  static int row_cur = 0;
  static uint32_t last_prep = 0, pl_us = 0, pl_n = 0, pl_log = 0;
  if (s_idle_dirty) {
    s_idle_dirty = false;
    idle_bg_rows(st, 0, 239);
    row_cur = 0;
    idle_planet_prep(st); last_prep = millis();
    idle_planet_step(true);
  } else {
    // Trabalho pesado dividido em pedaços iguais por quadro (antes vinha tudo junto num quadro só = engasgo):
    //   céu: inteiro a cada quadro na troca de clima; parado, 24 linhas a cada 2 quadros (ele quase não muda)
    //   luz do planeta: 1/6 por quadro, um ciclo a cada 0,5 s (troca de clima) ou 1,5 s
    static int fr = 0; fr++;
    if (s_trans) {                                     // troca de clima: céu INTEIRO a cada quadro (sem faixas/blocos)
      idle_bg_rows(st, 0, 239);
      row_cur = 0;
    } else if (fr & 1) {
      int passo = 24;
      int y1 = row_cur + passo - 1;
      if (y1 > 239) y1 = 239;                          // nunca passar da última linha (passava e travava a tela)
      idle_bg_rows(st, row_cur, y1);
      row_cur = y1 >= 239 ? 0 : y1 + 1;
    }
    if (s_trans) idle_planet_clouds(st);               // nuvens do planeta acompanham o céu a cada quadro (sem degrau)
    static int prep_cur = -1;
    if (prep_cur < 0 && millis() - last_prep > 1500u) { prep_cur = 0; last_prep = millis(); }
    if (prep_cur >= 0) {
      int chunk = s_npg / 6 + 1;
      idle_planet_prep(st, prep_cur, prep_cur + chunk);
      prep_cur += chunk;
      if (prep_cur >= s_npg) prep_cur = -1;
    }
  }
  if (s_bg_ok) memcpy(spr.getBuffer(), bgIdle.getBuffer(), 320 * 240 * 2);
  else for (int y = 0; y < 240; y += 8) spr.fillRect(0, y, 320, 8, cm(P.bg0, P.bg1, y / 240.0f));
  s_fb = (uint16_t*)spr.getBuffer();
  uint32_t us0 = micros();
  if (!s_idle_dirty) idle_planet_step(false);           // 1/3 do globo por quadro, no buffer escondido
  pl_us += micros() - us0; pl_n++;
  idle_planet_copy();
  if (millis() - pl_log > 30000 && pl_n) { pl_log = millis(); TLOG("[TELA] planeta: %u ms por quadro\n", (unsigned)(pl_us / pl_n / 1000)); pl_us = pl_n = 0; }
  if (flash) {                                          // raio em zigue-zague até perto do planeta
    uint32_t seed = s_bolt_at;
    int x = s_bolt_x, y = 0;
    while (y < 140 && y < s_rim[x < 0 ? 0 : (x > 319 ? 319 : x)] - 6) {
      seed = seed * 1103515245u + 12345u;
      int nx = x + (int)((seed >> 16) % 23) - 11, ny = y + 10 + (int)((seed >> 20) % 10);
      if (nx < 1) nx = 1; if (nx > 318) nx = 318;
      spr.drawWideLine(x, y, nx, ny, 1.6f, cm(s_sky[y], 0xE8EEFF, 0.55f));
      spr.drawLine(x, y, nx, ny, c565(0xFFFFFF));
      x = nx; y = ny;
    }
  }
  const float T = s_tt, D = st.D, G = st.G, nv = st.nv;
  if (nv > 0.02f) {                                     // estrelas (só à noite)
    for (int i = 0; i < N_STARS; i++) {
      if (sy[i] >= s_rim[sx[i]] - 2) continue;
      float o = nv * (sy[i] < 110 ? 1 : 0.5f) * sb[i] * (0.6f + 0.4f * sinf(T * 0.12f + sp[i]));
      spr.drawPixel(sx[i], sy[i], over_sky(sy[i], 0xFFFFFF, o));
    }
    static const int16_t bx[] = {36, 212, 278, 120}, by[] = {120, 28, 132, 22};
    for (int i = 0; i < 4; i++) {
      float o = nv * (0.55f + 0.45f * sinf(T * 0.07f + i * 2.1f));
      uint16_t c = over_sky(by[i], 0xFFFFFF, o), c2 = over_sky(by[i], 0xFFFFFF, o * 0.45f);
      spr.drawPixel(bx[i], by[i], c);
      spr.drawPixel(bx[i] - 1, by[i], c2); spr.drawPixel(bx[i] + 1, by[i], c2);
      spr.drawPixel(bx[i], by[i] - 1, c2); spr.drawPixel(bx[i], by[i] + 1, c2);
    }
    uint32_t ms = millis() % 17000;                     // estrela cadente
    if (nv > 0.5f && ms <= 800) {
      float p = ms / 800.0f, hx = 30 + p * 170, hy = 12 + p * 52;
      for (int i = 0; i < 26; i++) {
        float q = i / 26.0f;
        int x = hx - q * 34, y = hy - q * 10.4f;
        spr.drawPixel(x, y, over_sky(y, 0xFFFFFF, nv * (1 - q) * (1 - p * 0.6f)));
      }
      spr.fillCircle(hx, hy, 1, over_sky((int)hy, 0xFFFFFF, nv * (1 - p * 0.5f)));
    }
  }
  {                                                     // sol (dia) ou lua (noite): sai do planeta e sobe pela esquerda
    float u = st.u, a = (1 - u) * (1 - u), b = 2 * u * (1 - u), c = u * u;
    float x = a * 64 + b * 44 + c * -22, y = a * 215 + b * 110 + c * 58, dim = 1 - st.ov * 0.85f;
    if (st.isDay) draw_sun(x, y, fminf(1, G), dim); else draw_moon(x, y, dim);
  }
  // (avião removido da tela inicial a pedido: deixava a tela carregada)
  // (foguete removido da tela inicial a pedido)
  float N = clamp01(1 - D - G * 0.6f);                  // núcleo: claro de dia, Andrômeda à noite
  orb_day(T, fminf(1, G), 1 - N);
  orb_night(T, N);
  if (st.rain > 0.02f) {                                // chuva (entra e sai aos poucos)
    if (!s_drops_init) { for (int i = 0; i < N_DROPS; i++) { s_dx[i] = rrnd() * 360; s_dy[i] = rrnd() * 200; s_ds[i] = 0.7f + rrnd() * 0.6f; } s_drops_init = true; }
    static float last = 0;
    float k = (T - last) * 40 / 16.7f; if (k > 3 || k < 0) k = 3; last = T;   // passo pelo tempo real (não pelo quadro)
    // Intensidade pelo tipo de chuva (antes era tudo igual: garoa parecia temporal).
    //   garoa: poucas gotas, lentas e curtas | chuva fraca | chuva | forte | tempestade (inclinada)
    int c = wcode_now(), n; float vy, vx, len, alfa; bool reta;
    if (st.W == 3)                               { n = 60; vy = 3.6f; vx = 1.0f;  len = 7; alfa = 0.50f; reta = false; }
    else if (c >= 51 && c <= 57)                 { n = 16; vy = 1.1f; vx = 0.1f;  len = 3; alfa = 0.32f; reta = true; }
    else if (c == 61 || c == 80 || c == 71)      { n = 28; vy = 1.7f; vx = 0.2f;  len = 4; alfa = 0.40f; reta = true; }
    else if (c == 65 || c == 82 || c == 75)      { n = 55; vy = 2.8f; vx = 0.5f;  len = 6; alfa = 0.50f; reta = false; }
    else                                         { n = 40; vy = 2.2f; vx = 0.3f;  len = 5; alfa = 0.45f; reta = true; }
    uint32_t dc = D > 0.3f ? 0xE1ECF8 : 0xAAB9D7;
    float da = (D > 0.3f ? 1.0f : 0.85f) * alfa, sx2 = vx * len / vy;
    n = (int)(n * st.rain + 0.5f);
    {                                             // rastro do tamanho do passo do quadro: a gota "escorre" em vez de pular
      float passo = vy * k * 0.9f;
      if (len < passo) { len = passo > 12 ? 12 : passo; sx2 = vx * len / vy; }
    }
    for (int i = 0; i < n && i < N_DROPS; i++) {
      s_dy[i] += vy * s_ds[i] * k;
      s_dx[i] -= vx * k;
      int xi = (int)s_dx[i]; xi = xi < 0 ? 0 : (xi > 319 ? 319 : xi);
      if (s_dy[i] > s_rim[xi]) { s_dy[i] = rrnd() * 20; s_dx[i] = rrnd() * 360; continue; }
      if (s_dy[i] + len >= s_rim[xi] || s_dx[i] < 0 || s_dx[i] >= 320) continue;
      uint16_t col = over_sky((int)s_dy[i], dc, da);
      if (reta) spr.drawFastVLine((int)s_dx[i], (int)s_dy[i], (int)len, col);   // gota reta: bem mais leve
      else spr.drawLine((int)s_dx[i], (int)s_dy[i], (int)(s_dx[i] - sx2), (int)(s_dy[i] + len), col);
    }
  }

  // hora, data e clima — mesmas fontes e posições de antes (textos em branco com sombra sobre o planeta)
  char hh[8] = "--:--";
  if (have) snprintf(hh, sizeof(hh), "%02d:%02d", t.tm_hour, t.tm_min);
  s_clock_bg = s_sky[30];
  spr.setFont(&F40);                                      // Space Grotesk Bold 40
  spr.setTextDatum(textdatum_t::baseline_left);
  draw_clock(hh, 12, 44);
  const uint16_t SH = c565(0x05060A), TX = c565(P.text);
  auto shadow_str = [&](const char* s, int x, int y) { spr.setTextColor(SH); spr.drawString(s, x + 1, y + 1); spr.setTextColor(TX); spr.drawString(s, x, y); };
  spr.setFont(&F12);                                      // Inter 12
  int date_end = 14;
  bool tem_ag = ag_has_line();       // rodapé: linha do próximo compromisso embaixo da data
  if (have) {
    char d[48];
    snprintf(d, sizeof(d), "%s, %d de %s", DIAS[t.tm_wday], t.tm_mday, MESES[t.tm_mon]);
    shadow_str(d, 14, tem_ag ? 207 : 225);
    if (!tem_ag) date_end = 14 + spr.textWidth(d);
  }
  {
    char tt[12];
    if (s_temp > -100) snprintf(tt, sizeof(tt), "%d°", s_temp);
    else snprintf(tt, sizeof(tt), "--°");
    spr.setFont(&F24);
    spr.setTextDatum(textdatum_t::baseline_right);
    shadow_str(tt, 306, 206);
  }
  spr.setFont(&F12);
  spr.setTextDatum(textdatum_t::baseline_right);
  char cl[80];
  if (s_desc[0]) snprintf(cl, sizeof(cl), "%s · %s", s_city, s_desc);
  else snprintf(cl, sizeof(cl), "%s", s_city);
  if (306 - spr.textWidth(cl) < date_end + 10) snprintf(cl, sizeof(cl), "%s", s_desc[0] ? s_desc : s_city);
  shadow_str(cl, 306, 225);
  int cl_x = 306 - spr.textWidth(cl);
  s_icons_sky = true; s_icons_lit = st.lit;
  draw_status_icons();                                    // engrenagem, Wi-Fi e microfone (toque igual)
  s_icons_sky = false;
  if (tem_ag) draw_ag_line(14, 225, cl_x - 12 - 14);       // próximo compromisso (toque abre a Agenda)
  draw_mu_chip();                                         // player fechado com música: equalizador abre de novo
  {                                                       // demo do clima: etiqueta com a etapa
    int i = demo_stage();
    if (i >= 0) {
      char b[48]; snprintf(b, sizeof(b), "Demo %d/%d · %s", i + 1, DEMO_N, DEMO_NOME[i]);
      spr.setFont(&F11);
      int w = spr.textWidth(b) + 20;
      spr.fillRoundRect(160 - w / 2, 150, w, 20, 10, c565(0x121212));
      spr.setTextDatum(textdatum_t::middle_center); spr.setTextColor(c565(0xFFFFFF));
      spr.drawString(b, 160, 160);
    }
  }
}

static bool weather_active() { return s_ndays > 0 && (int32_t)(s_wx_until - millis()) > 0; }

#define WX_BACK_X 20                             // botão voltar da tela Clima
#define WX_BACK_Y 20
// =====================================================================================================
// CLIMA (v3136): fundo de foto do céu + colina (muda com o clima e a hora), cartões de "vidro" desfocado,
// próximas horas como no app de clima do celular, lista dos próximos dias e detalhe do dia.
// Mesmas fontes de antes (F36, F18, F15, F12B, F12, F11, F10). Os fundos ficam em include/wx_bg.h (flash).
// =====================================================================================================
#include "wx_bg.h"
struct WxHourD { char lb[8]; int8_t t, pop; int16_t code; uint8_t kind, night; };   // kind 0 hora, 1 pôr, 2 nascer
static WxHourD s_wxh[6];
static volatile int s_wxh_n = 0, s_feels = -100;
static char s_wx_sum[64] = "";
static volatile int s_wx_page = 0;               // 0 Clima, 1 Próximos dias
static volatile int s_wx_from = 0;               // página que abriu o detalhe (para o voltar)
static LGFX_Sprite wxBg(&tft);                   // fundo pronto da página (foto + vidro). A foto desfocada é aberta
                                                 // por um instante no próprio quadro (spr), sem buffer extra.
// Céu em movimento: faixa 384x96 (64 colunas de céu limpo à esquerda). As nuvens vão para a direita e voltam,
// devagar, sem repetir a imagem e sem passar por cima do texto da esquerda.
#define WX_SKY_H 116                             // céu até a linha do morro
static LGFX_Sprite wxSky(&tft);
static bool s_sky_ok = false;
static volatile int s_wx_band = 0;               // linhas de cima que mexem na página atual (o resto fica parado)
static int s_wxbg_key = -1, s_wx_var = 0;
static uint32_t s_wx_avg = 0x30506A;             // cor média do vidro (para a "mordida" da lua nos ícones)
// Véu dos cartões de vidro por fundo (0-5 originais, 6-15 transições; ver include/wx_bg.h)
static const uint32_t WX_TINT[16] = {0x286E46, 0x465569, 0x324155, 0x232337, 0x503264, 0x142350,
                                     0x37594F, 0x454559, 0x48506A, 0x4E3D65, 0x3C2D5E, 0x282855,
                                     0x1A2440, 0x141A2E, 0x26334B, 0x1C1F33};
static const uint8_t WX_TINT_A[16] = {102, 128, 140, 153, 115, 128, 106, 111, 124, 119, 119, 124, 140, 150, 140, 150};
// Fundo pelo clima e pela hora, com passos suaves no pôr e no nascer do sol:
//   tarde:  dia -> 1/3 -> 2/3 -> entardecer (pôr do sol) -> 1/3 -> 2/3 -> noite   (~2 h no total)
//   manhã: o caminho de volta, um pouco mais rápido. Chuva/tempestade: dia -> meio-termo -> noite chuvosa.
static int wx_variant() {
  int c = s_wcode;
  int w = (c >= 95) ? 3 : ((c >= 51 && c <= 67) || (c >= 71 && c <= 86)) ? 2 : (c == 3 || c == 45 || c == 48) ? 1 : 0;
  struct tm t;
  if (!getLocalTime(&t, 0)) return w;
  float hr = t.tm_hour + t.tm_min / 60.0f, rise = 6, set = 19.5f;
  if (s_wxd_n > 0) { rise = parse_hm(s_wxd[0].nasce, 6); set = parse_hm(s_wxd[0].poe, 19.5f); }
  float d = hr - set, e = hr - rise;
  if (w >= 2) {                                   // chuva / tempestade
    int noite = w == 2 ? 12 : 13, meio = w == 2 ? 14 : 15;
    if (fabsf(d) < 0.6f || fabsf(e) < 0.5f) return meio;
    return (hr < rise || hr > set) ? noite : w;
  }
  int p1 = w == 0 ? 6 : 8, p2 = w == 0 ? 7 : 9;   // 1/3 e 2/3 do caminho até o entardecer
  if (d >= -1.25f && d < 1.5f) {                  // em volta do pôr do sol
    if (d < -0.85f) return p1;
    if (d < -0.45f) return p2;
    if (d < 0.35f) return 4;
    if (d < 0.6f) return 10;
    if (d < 0.85f) return 11;
    return 5;
  }
  if (e >= -0.75f && e < 0.75f) {                 // em volta do nascer do sol
    if (e < -0.5f) return 11;
    if (e < -0.25f) return 10;
    if (e < 0.25f) return 4;
    if (e < 0.5f) return p2;
    return p1;
  }
  if (hr < rise || hr > set) return 5;            // noite
  return w;
}
static bool wx_bg_alloc() {
  LGFX_Sprite* s[1] = {&wxBg};
  for (auto g : s) {
    if (g->getBuffer()) continue;
    g->setPsram(true); g->setColorDepth(16);
    if (!g->createSprite(320, 240)) { Serial.println("[TELA] Sem memória para o fundo do Clima."); return false; }
  }
  if (!wxSky.getBuffer()) {                      // opcional: sem memória o céu só fica parado
    wxSky.setPsram(true); wxSky.setColorDepth(16);
    s_sky_ok = wxSky.createSprite(384, WX_SKY_H) != nullptr;
    TLOG("[TELA] Céu animado do Clima: %s | PSRAM livre %u KB, RAM interna livre %u KB\n",
                  s_sky_ok ? "ok" : "sem memória (fica parado)",
                  (unsigned)(ESP.getFreePsram() / 1024), (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
  }
  return true;
}
// Cartão de vidro: foto desfocada + véu da cor do clima + borda branca fina
static void wx_glass(int x, int y, int w, int h, int r, int v) {
  uint16_t* dst = (uint16_t*)wxBg.getBuffer();
  uint16_t* bl = (uint16_t*)spr.getBuffer();      // foto desfocada (aberta no quadro durante a montagem)
  uint32_t tc = WX_TINT[v]; int a = WX_TINT_A[v];
  int tr = (tc >> 16) & 255, tg = (tc >> 8) & 255, tb = tc & 255;
  uint32_t sr = 0, sg = 0, sb = 0, n = 0;
  for (int yy = y; yy < y + h; yy++)
    for (int xx = x; xx < x + w; xx++) {
      int dx = xx < x + r ? x + r - xx : (xx >= x + w - r ? xx - (x + w - r - 1) : 0);
      int dy = yy < y + r ? y + r - yy : (yy >= y + h - r ? yy - (y + h - r - 1) : 0);
      if (dx * dx + dy * dy > r * r) continue;
      if ((unsigned)xx >= 320 || (unsigned)yy >= 240) continue;
      uint16_t c = bsw(bl[yy * 320 + xx]);
      int cr = (c >> 11) << 3, cg = ((c >> 5) & 63) << 2, cb = (c & 31) << 3;
      cr += ((tr - cr) * a) >> 8; cg += ((tg - cg) * a) >> 8; cb += ((tb - cb) * a) >> 8;
      bool edge = dx * dx + dy * dy > (r - 1) * (r - 1) || xx == x || xx == x + w - 1 || yy == y || yy == y + h - 1;
      if (edge) { cr += (255 - cr) * 51 >> 8; cg += (255 - cg) * 51 >> 8; cb += (255 - cb) * 51 >> 8; }
      dst[yy * 320 + xx] = bsw((uint16_t)(((cr & 0xF8) << 8) | ((cg & 0xFC) << 3) | (cb >> 3)));
      sr += cr; sg += cg; sb += cb; n++;
    }
  if (n) s_wx_avg = ((sr / n) << 16) | ((sg / n) << 8) | (sb / n);
}
static void wx_back_glass(int v) {               // botão voltar redondo de vidro
  uint16_t* dst = (uint16_t*)wxBg.getBuffer();
  uint16_t* bl = (uint16_t*)spr.getBuffer();      // foto desfocada (aberta no quadro durante a montagem)
  for (int yy = WX_BACK_Y - 13; yy <= WX_BACK_Y + 13; yy++)
    for (int xx = WX_BACK_X - 13; xx <= WX_BACK_X + 13; xx++) {
      int dx = xx - WX_BACK_X, dy = yy - WX_BACK_Y;
      if (dx * dx + dy * dy > 169) continue;
      uint16_t c = bsw(bl[yy * 320 + xx]);
      int cr = (c >> 11) << 3, cg = ((c >> 5) & 63) << 2, cb = (c & 31) << 3;
      cr += (255 - cr) * 56 >> 8; cg += (255 - cg) * 56 >> 8; cb += (255 - cb) * 56 >> 8;
      dst[yy * 320 + xx] = bsw((uint16_t)(((cr & 0xF8) << 8) | ((cg & 0xFC) << 3) | (cb >> 3)));
    }
}
// A textura do céu que anda (384 px) também tem a lua/sol desenhados (64 px à direita da foto parada).
// Como ela desliza com as nuvens, a lua "andava junto". Apaga o astro dessa textura: fica só na foto, parado.
static void wx_sky_erase_astro(int v) {
  bool lua = (v == 5 || v == 11), sol = (v == 4 || v == 7 || v == 9 || v == 10);
  if (!lua && !sol) return;
  const int cx = (lua ? 290 : 250) + 64, cy = lua ? 26 : 104, r0 = lua ? 22 : 30, r1 = lua ? 38 : 56;
  uint16_t* k = (uint16_t*)wxSky.getBuffer();
  static uint16_t lin[384];
  // Em cada linha, troca o disco (lua + brilho) por uma transição suave entre o céu da esquerda e da direita
  // (parece um fiapo de nuvem, que já anda na horizontal).
  for (int y = cy - r1; y <= cy + r1; y++) {
    if (y < 0 || y >= WX_SKY_H) continue;
    int h = (int)sqrtf((float)(r1 * r1 - (y - cy) * (y - cy)));
    int xl = cx - h - 2 < 0 ? 0 : cx - h - 2, xr = cx + h + 2 > 383 ? 383 : cx + h + 2;
    uint16_t* row = k + y * 384;
    memcpy(lin, row, sizeof(lin));
    uint16_t ul = __builtin_bswap16(lin[xl]), ur = __builtin_bswap16(lin[xr]);
    int lr = (ul >> 11) & 31, lg = (ul >> 5) & 63, lb = ul & 31, rr = (ur >> 11) & 31, rg = (ur >> 5) & 63, rb = ur & 31;
    for (int x = (cx - h < 0 ? 0 : cx - h); x <= cx + h && x < 384; x++) {
      int ex = x - cx, ey = y - cy, dd = (int)sqrtf((float)(ex * ex + ey * ey));
      int w = dd <= r0 ? 256 : (dd >= r1 ? 0 : 256 * (r1 - dd) / (r1 - r0));
      if (!w) continue;
      int a = xr > xl ? 256 * (x - xl) / (xr - xl) : 128;
      int tr = (lr * (256 - a) + rr * a) >> 8, tg = (lg * (256 - a) + rg * a) >> 8, tb = (lb * (256 - a) + rb * a) >> 8;
      uint16_t u = __builtin_bswap16(lin[x]);
      int r = (((u >> 11) & 31) * (256 - w) + tr * w) >> 8;
      int g = (((u >> 5) & 63) * (256 - w) + tg * w) >> 8;
      int b = ((u & 31) * (256 - w) + tb * w) >> 8;
      row[x] = __builtin_bswap16((uint16_t)((r << 11) | (g << 5) | b));
    }
  }
}

// Monta (só quando muda o clima/hora ou a página) a foto + os cartões de vidro no sprite wxBg
static bool wx_build_bg(int page) {
  if (!wx_bg_alloc()) return false;
  int v = wx_variant(), key = v * 4 + page;
  if (key == s_wxbg_key) return true;
  uint32_t t0 = millis();
  wxBg.drawJpg(WXBG[v].jpg, WXBG[v].len, 0, 0);
  spr.drawJpg(WXBG[v].blur, WXBG[v].blen, 0, 0);   // desfocada no quadro (ele é refeito logo depois)
  if (s_sky_ok) { wxSky.drawJpg(WXBG[v].sky, WXBG[v].slen, 0, 0); wx_sky_erase_astro(v); }   // lua/sol ficam parados
  s_wx_var = v;
  wx_back_glass(v);
  if (page == 0) wx_glass(6, 124, 308, 112, 16, v);                   // Clima: cartão das próximas horas
  else if (page == 1) wx_glass(6, 40, 308, 194, 16, v);               // Próximos dias: lista
  else { wx_glass(6, 96, 308, 86, 16, v); for (int i = 0; i < 4; i++) wx_glass(6 + i * 78, 188, 74, 46, 12, v); }   // detalhe
  s_wxbg_key = key;
  TLOG("[TELA] Fundo do Clima (%d, página %d) em %u ms\n", v, page, (unsigned)(millis() - t0));
  return true;
}
static inline uint16_t mix565s(uint16_t a, uint16_t b, int w) {   // a e b no formato do sprite (trocado); w 0..256 = b
  a = bsw(a); b = bsw(b);
  int r = ((a >> 11) * (256 - w) + (b >> 11) * w) >> 8;
  int g = (((a >> 5) & 63) * (256 - w) + ((b >> 5) & 63) * w) >> 8;
  int bl = ((a & 31) * (256 - w) + (b & 31) * w) >> 8;
  return bsw((uint16_t)((r << 11) | (g << 5) | bl));
}
// Nuvens andando devagar, sempre para a direita (o vento não muda): o céu desliza ~1 px/s por 60 s e,
// nos últimos 6 s, se funde suavemente com o começo de novo (sem pular e sem repetir a imagem espelhada).
// Usa a mesma faixa 384x116 de antes: nenhuma memória a mais.
#define WX_SKY_P  60000UL                // ms de uma passada
#define WX_SKY_F  6000UL                 // ms da fusão no fim
struct SkyPos { int q1, q2, a; };        // posições em 1/256 px (q2 = começo da próxima passada) e mistura 0..255
static SkyPos wx_sky_pos() {
  uint32_t t = millis() % WX_SKY_P;
  SkyPos p;
  p.q1 = (int)((59.0f - 57.0f * t / (float)WX_SKY_P) * 256);                 // 59 -> 2 px: nuvens vão para a direita
  if (t >= WX_SKY_P - WX_SKY_F) {
    p.q2 = (int)((59.0f + 57.0f * (WX_SKY_P - t) / (float)WX_SKY_P) * 256);  // já andando, chega em 59 na virada
    p.a = (int)((t - (WX_SKY_P - WX_SKY_F)) * 255 / WX_SKY_F);
  } else { p.q2 = p.q1; p.a = 0; }
  return p;
}
static inline uint16_t sky_px(const uint16_t* row, int x, int q) {
  int i = x + (q >> 8), f = q & 255;
  if (i > 382) i = 382;
  return f ? mix565s(row[i], row[i + 1], f) : row[i];
}
static inline uint16_t sky_mix(const uint16_t* row, int x, const SkyPos& p) {
  uint16_t m = sky_px(row, x, p.q1);
  return p.a ? mix565s(m, sky_px(row, x, p.q2), p.a) : m;
}
// Mapas da faixa animada (PSRAM): peso do céu em movimento por pixel (0 = parado, 255 = todo) e máscara do texto
static uint8_t* s_wmap = nullptr;     // 320 x WX_SKY_H
static uint8_t* s_tmask = nullptr;    // 1 = pixel de texto/ícone (não mexe)
static SkyPos s_cap;                  // posição do céu no último quadro completo
static bool s_frame_ok = false;
static void wx_sky_draw(int band, const SkyPos& p, bool masked) {
  uint16_t* dst = (uint16_t*)spr.getBuffer();
  const uint16_t* sk = (const uint16_t*)wxSky.getBuffer();
  const uint16_t* st = (const uint16_t*)wxBg.getBuffer();
  for (int y = 0; y < band; y++) {
    const uint16_t* row = sk + y * 384;
    const uint8_t* wm = s_wmap + y * 320;
    const uint8_t* tm = s_tmask + y * 320;
    uint16_t* d = dst + y * 320;
    for (int x = 0; x < 320; x++) {
      int w = wm[x];
      if (!w || (masked && tm[x])) continue;
      uint16_t m = sky_mix(row, x, p);
      d[x] = w == 255 ? m : mix565s(st[y * 320 + x], m, w);
    }
  }
}
static void wx_sky_anim(int page) {
  int band = page == 0 ? WX_SKY_H : page == 1 ? 40 : 94;
  if (s_sky_ok && !s_wmap) {
    s_wmap = (uint8_t*)ps_malloc(320 * WX_SKY_H); s_tmask = (uint8_t*)ps_malloc(320 * WX_SKY_H);
    if (!s_wmap || !s_tmask) { Serial.println("[TELA] Sem memória para animar o céu (fica parado)."); s_sky_ok = false; }
  }
  s_wx_band = s_sky_ok ? band : 0;
  s_frame_ok = false;
  if (!s_sky_ok) return;
  int v = s_wx_var;
  bool lua = (v == 5 || v == 11), sol = (v == 4 || v == 7 || v == 9 || v == 10);   // ficam parados enquanto as nuvens andam
  int fx = lua ? 290 : 250, fy = lua ? 26 : 104, r0 = lua ? 14 : 22, r1 = lua ? 30 : 48;
  bool fixo = lua || sol;
  static float cr[320];                                       // linha do morro (a mesma das imagens)
  for (int x = 0; x < 320; x++) { float t = (x - 60) / 70.0f; cr[x] = 104 + 10 * powf(x / 320.0f, 1.3f) - 5 * expf(-t * t); }
  for (int y = 0; y < band; y++) {
    int fb = page == 0 ? 255 : (band - y < 12 ? (band - y) * 255 / 12 : 255);   // embaixo do cartão: volta ao céu parado
    for (int x = 0; x < 320; x++) {
      float dc = cr[x] - y;                                    // distância até o morro: as nuvens vão até perto dele
      int fc = dc >= 10 ? 255 : dc <= 3 ? 0 : (int)((dc - 3) * 255 / 7);
      int dx = x - WX_BACK_X, dy = y - WX_BACK_Y, w = fb < fc ? fb : fc;
      if (dx * dx + dy * dy <= 196) w = 0;                    // botão voltar de vidro
      else if (fixo) {
        int ex = x - fx, ey = y - fy, d2 = ex * ex + ey * ey;
        if (d2 < r1 * r1) { int dd = (int)sqrtf((float)d2); w = dd <= r0 ? 0 : w * (dd - r0) / (r1 - r0); }
      }
      s_wmap[y * 320 + x] = (uint8_t)w;
    }
  }
  s_cap = wx_sky_pos();
  wx_sky_draw(band, s_cap, false);
}
// Depois de desenhar textos/ícones: marca o que não é céu, para os quadros seguintes só mexerem nas nuvens
static void wx_capture() {
  if (s_wx_band <= 0) return;
  const uint16_t* p = (const uint16_t*)spr.getBuffer();
  const uint16_t* sk = (const uint16_t*)wxSky.getBuffer();
  const uint16_t* st = (const uint16_t*)wxBg.getBuffer();
  for (int y = 0; y < s_wx_band; y++) {             // o que difere do céu calculado = texto/ícone
    const uint16_t* row = sk + y * 384;
    for (int x = 0; x < 320; x++) {
      int i = y * 320 + x, w = s_wmap[i];
      if (!w) { s_tmask[i] = 0; continue; }
      uint16_t m = sky_mix(row, x, s_cap);
      uint16_t e = w == 255 ? m : mix565s(st[i], m, w);
      s_tmask[i] = p[i] != e;
    }
  }
  s_frame_ok = true;
}
// Quadro só do céu (rápido): sem redesenhar texto; envia só a faixa de cima
// Sai do Clima: devolve a memória (fundo, céu e mapas, ~360 KB de PSRAM) para a IA e o resto do sistema
static void wx_free() {
  if (!wxBg.getBuffer() && !wxSky.getBuffer()) return;
  wxBg.deleteSprite(); wxSky.deleteSprite();
  free(s_wmap); free(s_tmask); s_wmap = nullptr; s_tmask = nullptr;
  s_sky_ok = false; s_frame_ok = false; s_wx_band = 0; s_wxbg_key = -1;
  TLOG("[TELA] Clima fechado: memória liberada (PSRAM livre %u KB)\n", (unsigned)(ESP.getFreePsram() / 1024));
}
static void wx_sky_frame(const SkyPos& p) {
  wx_sky_draw(s_wx_band, p, true);
  tft.pushImage(0, 0, 320, s_wx_band, (lgfx::swap565_t*)spr.getBuffer());
}
static void wx_begin(int page) {                 // copia o fundo pronto para o quadro
  if (wx_build_bg(page)) { memcpy(spr.getBuffer(), wxBg.getBuffer(), 320 * 240 * 2); wx_sky_anim(page); }
  else { spr.fillScreen(c565(ui_bg())); s_wx_band = 0; }
  spr.drawWideLine(WX_BACK_X + 3, WX_BACK_Y - 6, WX_BACK_X - 3, WX_BACK_Y, 1.6f, 0xFFFF);
  spr.drawWideLine(WX_BACK_X - 3, WX_BACK_Y, WX_BACK_X + 3, WX_BACK_Y + 6, 1.6f, 0xFFFF);
}
// texto branco com sombra leve (legível sobre o céu e o vidro)
static void wx_text(const char* s, int x, int y, const lgfx::VLWfont* f, textdatum_t dt, uint16_t col = 0xFFFF) {
  spr.setFont(f); spr.setTextDatum(dt);
  spr.setTextColor(c565(0x0A1E3C)); spr.drawString(s, x + 1, y + 1);
  spr.setTextColor(col); spr.drawString(s, x, y);
}
static void wx_pin(int x, int y) {
  spr.drawCircle(x, y - 2, 4, 0xFFFF); spr.drawCircle(x, y - 2, 1, 0xFFFF);
  spr.drawLine(x - 3, y, x, y + 5, 0xFFFF); spr.drawLine(x + 3, y, x, y + 5, 0xFFFF);
}
static void wx_arrow(int x, int y, bool up) {    // seta pequena ↑ ↓ (desenhada: a fonte não tem o caractere)
  spr.drawFastVLine(x, y - 4, 9, 0xFFFF);
  if (up) { spr.drawLine(x, y - 4, x - 3, y - 1, 0xFFFF); spr.drawLine(x, y - 4, x + 3, y - 1, 0xFFFF); }
  else    { spr.drawLine(x, y + 4, x - 3, y + 1, 0xFFFF); spr.drawLine(x, y + 4, x + 3, y + 1, 0xFFFF); }
}
static void wx_drop(int x, int y) {              // gotinha da chance de chuva
  uint16_t c = c565(0xDDEBFF);
  spr.fillCircle(x, y + 1, 2, c);
  spr.fillTriangle(x - 2, y + 1, x + 2, y + 1, x, y - 3, c);
}
static void wx_chev(int x, int y) { spr.drawLine(x, y - 3, x + 3, y, 0xFFFF); spr.drawLine(x + 3, y, x, y + 3, 0xFFFF); }
static void wx_sunset_icon(int cx, int cy, bool rise) {
  uint16_t c = c565(rise ? 0xFFC94D : 0xFF9E8A);
  spr.fillArc(cx, cy + 3, 6, 0, 180, 360, c);
  spr.drawFastHLine(cx - 8, cy + 4, 17, 0xFFFF);
}
static const char* wx_short(int c) {
  if (c <= 0) return "Céu limpo";
  if (c == 1) return "Poucas nuvens";
  if (c == 2) return "Parcialmente nublado";
  if (c == 3) return "Nublado";
  if (c == 45 || c == 48) return "Neblina";
  if (c >= 51 && c <= 57) return "Garoa";
  if ((c >= 61 && c <= 67) || (c >= 80 && c <= 82)) return "Chuva";
  if ((c >= 71 && c <= 77) || c == 85 || c == 86) return "Neve";
  if (c >= 95) return "Tempestade";
  return "";
}

// ---------------------- CLIMA: tela principal ------------------------
static void screen_weather() {
  wx_begin(0);
  char b[64];
  wx_pin(44, 19);
  wx_text(s_city, 52, 24, &F12B, textdatum_t::baseline_left);
  if (s_temp > -100) snprintf(b, sizeof(b), "%d°", s_temp); else snprintf(b, sizeof(b), "--°");
  wx_text(b, 12, 30, &F36, textdatum_t::top_left);
  const char* cond = s_desc[0] ? s_desc : wx_short(s_wcode);
  char cd[48]; snprintf(cd, sizeof(cd), "%s", cond);
  if (cd[0] >= 'a' && cd[0] <= 'z') cd[0] -= 32;                       // "céu limpo" -> "Céu limpo"
  wx_text(cd, 14, 86, &F18, textdatum_t::baseline_left);
  // ↑ máx / ↓ mín · Sensação
  wx_arrow(18, 100, true);
  snprintf(b, sizeof(b), "%d° /", s_tmax); wx_text(b, 23, 104, &F12, textdatum_t::baseline_left);
  spr.setFont(&F12); int xw = 23 + spr.textWidth(b) + 7;
  wx_arrow(xw, 100, false);
  if (s_feels > -100) snprintf(b, sizeof(b), "%d°  ·  Sensação %d°", s_tmin, s_feels); else snprintf(b, sizeof(b), "%d°", s_tmin);
  wx_text(b, xw + 5, 104, &F12, textdatum_t::baseline_left);
  // cartão: resumo + "Próximos dias ›"
  {                                              // resumo: cabe à esquerda do "Próximos dias ›" (diminui ou corta)
    spr.setFont(&F11); int lim = 294 - spr.textWidth("Próximos dias") - 12 - 18;
    char sm[64]; snprintf(sm, sizeof(sm), "%s", s_wx_sum);
    const lgfx::VLWfont* f = &F12B;
    spr.setFont(f);
    if (spr.textWidth(sm) > lim) { f = &F11; spr.setFont(f); }
    while (spr.textWidth(sm) > lim) {                 // corta na última pausa (". " ou " · "), senão palavra por palavra
      char* p = strrchr(sm, ' ');
      if (!p) break;
      *p = 0;
      size_t L = strlen(sm);
      while (L && (sm[L - 1] == '.' || sm[L - 1] == ',')) sm[--L] = 0;
      if (L >= 2 && (unsigned char)sm[L - 2] == 0xC2 && (unsigned char)sm[L - 1] == 0xB7) { sm[L - 2] = 0; L -= 2; while (L && sm[L - 1] == ' ') sm[--L] = 0; }
    }
    wx_text(sm, 18, 140, f, textdatum_t::baseline_left);
  }
  wx_text("Próximos dias", 294, 140, &F11, textdatum_t::baseline_right);
  wx_chev(298, 136);
  spr.drawFastHLine(18, 146, 284, cm(s_wx_avg, 0xFFFFFF, 0.25f));
  // próximas horas
  int n = s_wxh_n; if (n > 6) n = 6;
  int tmn = 99, tmx = -99;
  for (int i = 0; i < n; i++) if (!s_wxh[i].kind) { if (s_wxh[i].t < tmn) tmn = s_wxh[i].t; if (s_wxh[i].t > tmx) tmx = s_wxh[i].t; }
  float span = tmx > tmn ? (float)(tmx - tmn) : 1;
  int px = -1, py = -1;
  for (int i = 0; i < n; i++) {
    const WxHourD& h = s_wxh[i];
    int x = 34 + i * 50;
    wx_text(h.lb, x, 160, &F10, textdatum_t::baseline_center, c565(0xEEF3FA));
    if (h.kind) { wx_sunset_icon(x, 174, h.kind == 2); wx_text(h.kind == 2 ? "Nasc." : "Pôr", x, 196, &F12B, textdatum_t::baseline_center); continue; }
    draw_wx_icon(x, 176, 17, h.code, h.night, s_wx_avg);
    snprintf(b, sizeof(b), "%d°", h.t); wx_text(b, x, 197, &F15, textdatum_t::baseline_center);
    int y = 216 - (int)((h.t - tmn) / span * 7);
    if (px >= 0) spr.drawWideLine(px, py, x, y, 0.9f, cm(s_wx_avg, 0xFFFFFF, 0.8f));
    px = x; py = y;
    wx_drop(x - 10, 226);
    snprintf(b, sizeof(b), "%d%%", h.pop); wx_text(b, x + 3, 229, &F10, textdatum_t::baseline_center, c565(0xEEF3FA));
  }
  for (int i = 0; i < n; i++) if (!s_wxh[i].kind) spr.fillCircle(34 + i * 50, 216 - (int)((s_wxh[i].t - tmn) / span * 7), 2, 0xFFFF);
}

// ---------------------- CLIMA: próximos dias -------------------------
static void screen_weather_days() {
  wx_begin(1);
  wx_text("Próximos dias", 42, 27, &F18, textdatum_t::baseline_left);
  wx_text(s_city, 306, 25, &F12, textdatum_t::baseline_right, c565(0xEEF3FA));
  int n = s_wxd_n; if (n > 5) n = 5;
  int gmn = 99, gmx = -99;
  for (int i = 0; i < n; i++) { if (s_wxd[i].tmin < gmn) gmn = s_wxd[i].tmin; if (s_wxd[i].tmax > gmx) gmx = s_wxd[i].tmax; }
  float span = gmx > gmn ? (float)(gmx - gmn) : 1;
  char b[16];
  for (int i = 0; i < n; i++) {
    const WxDetail& d = s_wxd[i];
    int y = 62 + i * 37;
    if (i) spr.drawFastHLine(18, y - 19, 284, cm(s_wx_avg, 0xFFFFFF, 0.18f));
    wx_text(d.dia, 20, y + 4, &F12B, textdatum_t::baseline_left);
    draw_wx_icon(128, y, 18, d.code, false, s_wx_avg);
    if (d.pop > 0) { wx_drop(152, y - 1); snprintf(b, sizeof(b), "%d%%", d.pop); wx_text(b, 158, y + 3, &F11, textdatum_t::baseline_left, c565(0xEEF3FA)); }
    snprintf(b, sizeof(b), "%d°", d.tmin); wx_text(b, 212, y + 4, &F12, textdatum_t::baseline_right, c565(0xDCE6F2));
    spr.fillRoundRect(218, y - 1, 56, 3, 1, cm(s_wx_avg, 0xFFFFFF, 0.25f));
    int a = 218 + (int)((d.tmin - gmn) / span * 56), e = 218 + (int)((d.tmax - gmn) / span * 56);
    if (e - a < 4) e = a + 4;
    for (int x = a; x < e; x++) spr.drawFastVLine(x, y - 1, 3, cm(0x9FE3FF, 0xFFD27A, (float)(x - a) / (e - a)));
    snprintf(b, sizeof(b), "%d°", d.tmax); wx_text(b, 302, y + 4, &F12B, textdatum_t::baseline_right);
  }
}

// ---------------------- CLIMA: detalhe do dia ------------------------
static void icon_drop(int cx, int cy, uint16_t c) {
  spr.fillCircle(cx, cy + 2, 4, c);
  spr.fillTriangle(cx - 4, cy + 1, cx + 4, cy + 1, cx, cy - 6, c);
}
static const char* const PERIODO[4] = {"madrugada", "manhã", "tarde", "noite"};
static void screen_weather_day(int di) {
  wx_begin(2);
  WxDetail d = s_wxd[di];
  char b[40];
  wx_text(d.dia, 42, 27, &F18, textdatum_t::baseline_left);
  wx_text(d.data, 306, 25, &F12, textdatum_t::baseline_right, c565(0xEEF3FA));
  draw_wx_icon(62, 64, 44, d.code, false, 0x6FA0D0);
  snprintf(b, sizeof(b), "%d°", d.tmax); wx_text(b, 98, 44, &F36, textdatum_t::top_left);
  spr.setFont(&F36); int tx = 98 + spr.textWidth(b) + 12;
  wx_arrow(tx + 2, 59, false);
  snprintf(b, sizeof(b), "%d°  ·  %s", d.tmin, d.desc[0] ? d.desc : wx_short(d.code));
  if (b[0]) { char* p = strstr(b, "·  "); if (p && p[3] >= 'a' && p[3] <= 'z') p[3] -= 32; }
  wx_text(b, tx + 8, 63, &F12B, textdatum_t::baseline_left);
  snprintf(b, sizeof(b), "Chance de chuva %d%%", d.pop);
  wx_text(b, tx, 81, &F12, textdatum_t::baseline_left, c565(0xEEF3FA));
  // curva da temperatura (0h-23h) no cartão de vidro
  const int X0 = 22, X1 = 298, YT = 118, YB = 158;
  int tmn = 127, tmx = -127;
  for (int h = 0; h < 24; h++) { if (d.t[h] < tmn) tmn = d.t[h]; if (d.t[h] > tmx) tmx = d.t[h]; }
  float span = tmx > tmn ? (float)(tmx - tmn) : 1.0f;
  auto pxf = [&](float h) { return X0 + h * (X1 - X0) / 23.0f; };
  auto pyf = [&](float t) { return YB - (t - tmn) / span * (YB - YT); };
  for (int h = 0; h < 23; h++) spr.drawWideLine(pxf(h), pyf(d.t[h]), pxf(h + 1), pyf(d.t[h + 1]), 1.0f, cm(s_wx_avg, 0xFFFFFF, 0.9f));
  if (di == 0) {                                        // hoje: marca a hora atual
    struct tm tt;
    if (getLocalTime(&tt, 0)) {
      int x = (int)pxf(tt.tm_hour + tt.tm_min / 60.0f);
      for (int y = YT - 6; y < YB + 4; y += 4) spr.drawFastVLine(x, y, 2, c565(0xFFE08A));
    }
  }
  static const int HP[4] = {3, 9, 15, 21};
  for (int k = 0; k < 4; k++) {
    int x = (int)pxf(HP[k]), y = (int)pyf(d.t[HP[k]]);
    spr.fillCircle(x, y, 3, 0xFFFF);
    snprintf(b, sizeof(b), "%d°", (int)d.t[HP[k]]);
    wx_text(b, x, y - 7, &F12B, textdatum_t::baseline_center);
    wx_text(PERIODO[k], x, 175, &F10, textdatum_t::baseline_center, c565(0xEEF3FA));
  }
  // 4 chips de vidro: chuva, vento, nascer e pôr do sol
  const char* lab[4] = {"chuva", "vento", "nascer", "pôr do sol"};
  char val[4][12];
  snprintf(val[0], 12, "%d%%", d.pop); snprintf(val[1], 12, "%d km/h", d.wind);
  snprintf(val[2], 12, "%s", d.nasce); snprintf(val[3], 12, "%s", d.poe);
  for (int i = 0; i < 4; i++) {
    int cx = 6 + i * 78 + 37;
    wx_text(lab[i], cx, 204, &F10, textdatum_t::baseline_center, c565(0xEEF3FA));
    wx_text(val[i], cx, 225, &F13, textdatum_t::baseline_center);
  }
}
static void wf_back_button();

// ---------------------------- AGENDA ---------------------------------
// Cards do Google Agenda (dados vêm do main pela ponte). Rolagem com o dedo, com inércia; o cabeçalho do dia
// fica preso no topo. Fecha pelo voltar ou sozinha em 1 min sem toque.
#define AG_MAX 60
#define AG_VY0 42                                // início da lista (abaixo do título)
static AgItem* s_ag = nullptr;                   // cópia da tarefa da tela
static AgItem* s_ag_in = nullptr;                // o main escreve aqui
static int s_ag_n = 0, s_ag_in_n = 0;
static volatile int s_ag_st = 0, s_ag_in_st = 0;
static volatile bool s_ag_new = false, s_ag_req = false, s_ag_dirty = false;
static portMUX_TYPE s_ag_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_agn_q[32] = "", s_agn_t[48] = "";
static volatile int s_agn_cat = 0;
static volatile uint32_t s_ag_until = 0;
static float s_ag_sc = 0, s_ag_v = 0, s_ag_sc0 = 0, s_ag_fy = 0;
static bool s_ag_drag = false;
static int s_ag_y0 = 0;
static bool ag_active() { return (int32_t)(s_ag_until - millis()) > 0; }

static uint32_t ag_col(int cat) {
  switch (cat) {
    case 1: return U.c1;                                   // estudo
    case 2: return U.c3;                                   // esporte
    case 3: return U.c2;                                   // saúde
    case 4: return s_ui_light ? 0x2B6FD0 : 0x5AA9FF;       // reunião
    case 5: return s_ui_light ? 0xB86E00 : 0xFFC14D;       // festa
    default: return U.muted;                               // outros
  }
}
// Ícone da categoria desenhado com formas simples (cx,cy = centro; k = escala; bg = cor de trás para os "furos")
static void ag_icon(int cat, int cx, int cy, float k, uint16_t c, uint16_t bg) {
  auto X = [&](float v) { return (int)lroundf(cx + v * k); };
  auto Y = [&](float v) { return (int)lroundf(cy + v * k); };
  auto L = [&](float v) { return (int)lroundf(v * k); };
  switch (cat) {
    case 1:                                                // livro aberto
      spr.fillRoundRect(X(-9), Y(-6), L(18), L(13), L(2), c);
      spr.fillRect(X(-7), Y(-4), L(6), L(9), bg);
      spr.fillRect(X(1), Y(-4), L(6), L(9), bg);
      spr.drawFastHLine(X(-6), Y(-1), L(4), c); spr.drawFastHLine(X(2), Y(-1), L(4), c);
      spr.drawFastHLine(X(-6), Y(2), L(4), c);  spr.drawFastHLine(X(2), Y(2), L(4), c);
      break;
    case 2:                                                // bola
      spr.fillCircle(cx, cy, L(8), c);
      spr.fillCircle(cx, cy, L(8) - 2, bg);
      spr.fillCircle(cx, cy, L(3), c);
      for (int i = 0; i < 5; i++) {
        float a = -1.5708f + i * 1.2566f;
        spr.drawLine(cx + cosf(a) * L(3), cy + sinf(a) * L(3), cx + cosf(a) * (L(8) - 1), cy + sinf(a) * (L(8) - 1), c);
      }
      break;
    case 3:                                                // dente
      spr.fillRoundRect(X(-7), Y(-8), L(14), L(10), L(4), c);
      spr.fillTriangle(X(-7), Y(0), X(-1), Y(0), X(-5), Y(8), c);
      spr.fillTriangle(X(1), Y(0), X(7), Y(0), X(5), Y(8), c);
      spr.fillTriangle(X(-2), Y(-9), X(2), Y(-9), X(0), Y(-5), bg);
      break;
    case 4:                                                // câmera (reunião / Meet)
      spr.fillRoundRect(X(-9), Y(-5), L(12), L(10), L(2), c);
      spr.fillTriangle(X(4), Y(0), X(9), Y(-5), X(9), Y(5), c);
      break;
    case 5:                                                // bolo
      spr.fillRoundRect(X(-8), Y(0), L(16), L(7), L(1), c);
      spr.fillRoundRect(X(-6), Y(-4), L(12), L(5), L(1), c);
      spr.drawFastHLine(X(-8), Y(2), L(16), bg);
      spr.fillRect(X(-1), Y(-9), L(2) < 2 ? 2 : L(2), L(5), c);
      break;
    default:                                               // calendário
      spr.fillRoundRect(X(-8), Y(-6), L(16), L(14), L(2), c);
      spr.fillRect(X(-6), Y(-1), L(12), L(7), bg);
      spr.fillRect(X(-5), Y(-9), 2, L(4), c); spr.fillRect(X(3), Y(-9), 2, L(4), c);
      spr.fillRect(X(-4), Y(1), L(3), L(2), c);
      break;
  }
}
// altura total da lista (cabeçalho de dia 20 px + card 42 px)
static int ag_height() {
  int h = 0;
  for (int i = 0; i < s_ag_n; i++) { if (i == 0 || strcmp(s_ag[i].dia, s_ag[i - 1].dia) != 0) h += 20; h += 42; }
  return h + 6;
}
static void ag_take_new() {
  if (!s_ag_new || !s_ag || !s_ag_in) return;
  portENTER_CRITICAL(&s_ag_mux);
  memcpy(s_ag, s_ag_in, sizeof(AgItem) * s_ag_in_n);
  s_ag_n = s_ag_in_n; s_ag_st = s_ag_in_st; s_ag_new = false;
  portEXIT_CRITICAL(&s_ag_mux);
  s_ag_dirty = true;
}
static void screen_agenda() {
  const uint32_t BG = ui_bg(), CARD = ui_card();
  const int VH = 240 - AG_VY0;
  spr.fillScreen(c565(BG));
  int H = ag_height(), maxs = H > VH ? H - VH : 0;
  if (s_ag_sc > maxs) { s_ag_sc = maxs; s_ag_v = 0; }
  if (s_ag_sc < 0) { s_ag_sc = 0; s_ag_v = 0; }
  int y = AG_VY0 - (int)lroundf(s_ag_sc);
  const char* fixo = nullptr; bool fixo_hoje = false;
  spr.setClipRect(0, AG_VY0, 320, VH);
  for (int i = 0; i < s_ag_n; i++) {
    const AgItem& a = s_ag[i];
    if (i == 0 || strcmp(a.dia, s_ag[i - 1].dia) != 0) {
      if (y <= AG_VY0) { fixo = a.dia; fixo_hoje = a.hoje; }
      if (y + 20 > AG_VY0 && y < 240) {
        spr.setTextDatum(textdatum_t::baseline_left); spr.setFont(&F12B);
        spr.setTextColor(c565(a.hoje ? U.c1 : U.muted));
        spr.drawString(a.dia, 14, y + 15);
      }
      y += 20;
    }
    if (y + 42 > AG_VY0 && y < 240) {
      uint32_t col = ag_col(a.cat);
      spr.fillRoundRect(10, y, 300, 38, 8, c565(CARD));
      uint32_t ib = mix(CARD, col, s_ui_light ? 0.16f : 0.24f);
      spr.fillRoundRect(16, y + 5, 28, 28, 7, c565(ib));
      ag_icon(a.cat, 30, y + 19, 1.0f, c565(col), c565(ib));
      spr.setTextDatum(textdatum_t::baseline_left);
      spr.setFont(&F12B); spr.setTextColor(c565(U.text));
      draw_trunc(a.tit, 52, y + 17, 250);
      spr.setFont(&F11); spr.setTextColor(c565(U.muted));
      draw_trunc(a.sub, 52, y + 31, 250);
    }
    y += 42;
  }
  if (fixo && s_ag_sc > 1) {                     // dia preso no topo enquanto a lista passa
    spr.fillRect(0, AG_VY0, 320, 20, c565(BG));
    spr.setTextDatum(textdatum_t::baseline_left); spr.setFont(&F12B);
    spr.setTextColor(c565(fixo_hoje ? U.c1 : U.muted));
    spr.drawString(fixo, 14, AG_VY0 + 15);
  }
  spr.clearClipRect();
  if (maxs > 0) {                                // barrinha de rolagem
    int bh = VH * VH / H; if (bh < 16) bh = 16;
    int by = AG_VY0 + (int)((VH - bh) * (s_ag_sc / maxs));
    spr.fillRoundRect(314, by, 3, bh, 1, c565(mix(BG, U.muted, 0.6f)));
  }
  if (s_ag_n == 0) {                             // vazio / carregando / erro
    spr.setTextDatum(textdatum_t::middle_center);
    int st = s_ag_st;
    ag_icon(0, 160, 110, 1.6f, c565(mix(BG, U.muted, 0.7f)), c565(BG));
    spr.setFont(&F12B); spr.setTextColor(c565(U.text));
    spr.drawString(st == 0 ? "Carregando a agenda..." : st == 1 ? "Nada marcado até o fim do mês" :
                   st == 3 ? "Atualize o script da agenda" : "Sem conexão com a agenda", 160, 150);
    spr.setFont(&F11); spr.setTextColor(c565(U.muted));
    if (st == 1) spr.drawString("Peça: \"Voyager, marca dentista quinta às 15h\"", 160, 170);
    if (st == 3) spr.drawString("Publique a versão nova no Apps Script", 160, 170);
  }
  spr.fillRect(0, 0, 320, AG_VY0, c565(BG));     // título por cima da lista
  wf_back_button();
  spr.setTextDatum(textdatum_t::baseline_left);
  spr.setFont(&F18); spr.setTextColor(c565(U.text));
  spr.drawString("Agenda", 44, 27);
  if (s_ag_n > 0) {
    char b[32]; snprintf(b, sizeof(b), "%d compromisso%s", s_ag_n, s_ag_n > 1 ? "s" : "");
    spr.setTextDatum(textdatum_t::baseline_right); spr.setFont(&F11); spr.setTextColor(c565(U.muted));
    spr.drawString(b, 308, 25);
  }
  spr.drawFastHLine(0, AG_VY0 - 1, 320, c565(mix(BG, U.muted, 0.18f)));
}
static void ag_open() {
  s_ag_until = millis() + 60000; s_ag_sc = 0; s_ag_v = 0; s_ag_drag = false;
  s_ag_req = true; s_ag_dirty = true;
  s_wx_until = millis();                         // fecha o Clima se estiver aberto
}
// Toque na Agenda (chamado a cada leitura do touch): voltar, arrastar e soltar com inércia.
static void ag_touch(bool down, bool was_down, int tx, int ty) {
  if (down && !was_down) {
    s_ag_until = millis() + 60000;
    int bx = tx - WX_BACK_X, by = ty - WX_BACK_Y;
    if (bx * bx + by * by <= 900 || (tx < 60 && ty < 40)) {
      s_ag_until = millis(); s_ag_drag = false;
      TLOG("[TOQUE] Agenda: fecha\n");
      return;
    }
    s_ag_drag = true; s_ag_y0 = ty; s_ag_fy = ty; s_ag_sc0 = s_ag_sc; s_ag_v = 0;
    return;
  }
  if (down && s_ag_drag) {
    if (fabsf(ty - s_ag_fy) > 60) return;        // pulo do touch resistivo: ignora
    s_ag_fy = s_ag_fy * 0.55f + ty * 0.45f;      // suaviza o tremido da leitura
    float ns = s_ag_sc0 - (s_ag_fy - s_ag_y0);
    s_ag_v = s_ag_v * 0.5f + (ns - s_ag_sc) * 0.5f;
    if (ns != s_ag_sc) { s_ag_sc = ns; s_ag_dirty = true; }
    return;
  }
  if (!down && was_down && s_ag_drag) {
    s_ag_drag = false;
    if (fabsf(s_ag_v) < 1.0f) s_ag_v = 0;
    s_ag_v = s_ag_v > 30 ? 30 : (s_ag_v < -30 ? -30 : s_ag_v);
  }
}
// Próximo compromisso na tela inicial: uma linha no rodapé, embaixo da data (o céu e o Voyager ficam livres).
// Toque: x < 220, y >= 190.
static bool ag_has_line() { return s_agn_t[0] != 0 || s_ag_in_st == 1; }
static void draw_ag_line(int x, int y, int maxw) {
  char q[32], t[48]; int cat;
  portENTER_CRITICAL(&s_ag_mux);
  memcpy(q, s_agn_q, sizeof(q)); memcpy(t, s_agn_t, sizeof(t)); cat = s_agn_cat;
  portEXIT_CRITICAL(&s_ag_mux);
  uint32_t qc = 0xFFE7A8;                          // dourado claro (como no esboço)
  if (!t[0]) { snprintf(q, sizeof(q), "Agenda livre"); t[0] = 0; qc = P.text; cat = 0; }
  const uint16_t SH = c565(0x05060A);
  int cy = y - 5;
  ag_icon(cat, x + 6 + 1, cy + 1, 0.55f, SH, SH);   // sombra do ícone
  ag_icon(cat, x + 6, cy, 0.55f, c565(qc), c565(s_sky[cy < 0 ? 0 : (cy > 239 ? 239 : cy)]));
  int tx = x + 16;
  spr.setTextDatum(textdatum_t::baseline_left);
  spr.setFont(&F12B);
  spr.setTextColor(SH); spr.drawString(q, tx + 1, y + 1);
  spr.setTextColor(c565(qc)); spr.drawString(q, tx, y);
  tx += spr.textWidth(q);
  if (!t[0]) return;
  spr.setFont(&F12);
  char tt[56]; snprintf(tt, sizeof(tt), " · %s", t);
  int w = maxw - (tx - x);
  if (w < 30) return;
  spr.setTextColor(SH); draw_trunc(tt, tx + 1, y + 1, w);
  spr.setTextColor(c565(P.text)); draw_trunc(tt, tx, y, w);
}

// ---------------------------- TOQUE ----------------------------------
// Repouso: tocar na temperatura abre a tela Clima (fecha sozinha em 20 s ou com outro toque).
// Música: botões anterior / tocar-pausar / próxima (o comando vai ao WROOM pelo loop principal).
static volatile char s_touch_cmd = 0;            // 'P' anterior, 'T' tocar/pausar, 'N' próxima
static inline bool near_pt(int x, int y, int cx, int cy, int r) { return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r; }
// ---------------------------- WI-FI ----------------------------------
// Tocar no ícone do Wi-Fi (repouso) abre a lista de redes; tocar numa rede abre o teclado para a senha.
// A busca e a conexão rodam no loop principal (main.cpp); aqui só desenha e trata os toques.
enum WfMode : uint8_t { WF_OFF = 0, WF_LIST, WF_KEYS, WF_BUSY, WF_CFG, WF_MIC, WF_DIAG };   // WF_CFG = Configurações, WF_MIC = Microfone, WF_DIAG = Diagnóstico
static volatile uint8_t s_wf_mode = WF_OFF;
static volatile bool s_wf_dirty = true;
#define WF_MAX_NETS 12
struct WfNet { char ssid[33]; int8_t rssi; bool lock, saved; };
static WfNet s_wf_nets[WF_MAX_NETS];
static int s_wf_n = 0, s_wf_page = 0;
static char s_wf_cur[33] = "";                   // rede conectada agora
static volatile bool s_wf_scanning = false;
static portMUX_TYPE s_wf_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_wf_ssid[33] = "";                  // rede escolhida
static char s_wf_pass[64] = "";                  // senha digitada
static bool s_wf_shift = false, s_wf_sym = false, s_wf_show = false;
static volatile char s_wf_req = 0;               // 'S' buscar, 'C' conectar (lido pelo main)
static volatile int s_wf_st = 0;                 // tela "Conectando": 0 conectando, 1 conectou, 2 falhou
static char s_wf_msg[48] = "";
static uint32_t s_wf_st_at = 0;
static int s_wf_hit = -1; static uint32_t s_wf_hit_at = 0;   // tecla apertada (destaque rápido)
#define WF_ROWS 4                                // redes por página (a 5ª linha vira "mais redes")
static uint8_t s_kb_target = 0;                  // teclado: 0 = senha do Wi-Fi, 1 = cidade do clima
static char s_kb_city[33] = "";
static volatile int s_cfg_vv = 72, s_cfg_mv = 80;   // volumes (0-100) da voz e da música
static char s_ab_ver[16] = "", s_ab_ip[16] = "", s_ab_ssid[33] = "";
static volatile int s_ab_rssi = 0;
static inline char* kb_buf() { return s_kb_target == 1 ? s_kb_city : s_wf_pass; }
static inline size_t kb_cap() { return s_kb_target == 1 ? sizeof(s_kb_city) : sizeof(s_wf_pass); }

static void wf_back_button() {
  spr.fillCircle(WX_BACK_X, WX_BACK_Y, 14, c565(ui_card()));
  spr.drawWideLine(WX_BACK_X + 3, WX_BACK_Y - 6, WX_BACK_X - 3, WX_BACK_Y, 1.6f, c565(U.text));
  spr.drawWideLine(WX_BACK_X - 3, WX_BACK_Y, WX_BACK_X + 3, WX_BACK_Y + 6, 1.6f, c565(U.text));
}
static void wf_bars(int x, int y, int rssi, uint32_t col) {   // 4 barrinhas de sinal (x,y = canto de baixo à esquerda)
  int lv = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : 1;
  for (int i = 0; i < 4; i++) {
    int h = 4 + i * 3;
    spr.fillRect(x + i * 5, y - h, 3, h, i < lv ? c565(col) : cm(ui_card(), U.muted, 0.35f));
  }
}
static void wf_lock(int x, int y, uint32_t col) {             // cadeado pequeno (x,y = centro)
  spr.drawArc(x, y - 3, 3, 2, 180, 360, c565(col));
  spr.fillRect(x - 4, y - 2, 9, 7, c565(col));
}

static void screen_wifi_list() {
  const uint32_t BG = ui_bg(), CARD = ui_card();
  spr.fillScreen(c565(BG));
  wf_back_button();
  spr.setTextDatum(textdatum_t::baseline_left);
  spr.setFont(&F18); spr.setTextColor(c565(U.text));
  spr.drawString("Redes Wi-Fi", 44, 27);
  // botão "buscar de novo" (seta circular) no canto de cima à direita
  spr.fillCircle(296, 20, 14, c565(CARD));
  spr.drawArc(296, 20, 7, 6, 40, 320, c565(U.text));
  spr.fillTriangle(300, 11, 304, 17, 297, 17, c565(U.text));
  WfNet nets[WF_MAX_NETS]; int n; char cur[33];
  portENTER_CRITICAL(&s_wf_mux);
  n = s_wf_n; memcpy(nets, s_wf_nets, sizeof(nets)); memcpy(cur, s_wf_cur, sizeof(cur));
  portEXIT_CRITICAL(&s_wf_mux);
  if (s_wf_scanning) {
    spr.setTextDatum(textdatum_t::baseline_center);
    spr.setFont(&F13); spr.setTextColor(c565(U.muted));
    spr.drawString("Procurando redes...", 160, 130);
    for (int i = 0; i < 3; i++) {                     // pontinhos piscando em sequência
      float o = 0.3f + 0.7f * (0.5f + 0.5f * sinf(s_tt * 0.25f - i * 1.2f));
      spr.fillCircle(148 + i * 12, 148, 3, cm(BG, U.c1, o));
    }
    return;
  }
  if (n == 0) {
    spr.setTextDatum(textdatum_t::baseline_center);
    spr.setFont(&F13); spr.setTextColor(c565(U.muted));
    spr.drawString("Nenhuma rede encontrada", 160, 130);
    spr.setFont(&F11);
    spr.drawString("toque na seta para buscar de novo", 160, 150);
    return;
  }
  int pages = (n + WF_ROWS - 1) / WF_ROWS;
  if (s_wf_page >= pages) s_wf_page = 0;
  for (int r = 0; r < WF_ROWS; r++) {
    int i = s_wf_page * WF_ROWS + r;
    if (i >= n) break;
    int y = 44 + r * 39;
    bool is_cur = cur[0] && strcmp(nets[i].ssid, cur) == 0;
    spr.fillRoundRect(10, y, 300, 34, 9, c565(is_cur ? mix(CARD, U.c3, 0.18f) : CARD));
    spr.setTextDatum(textdatum_t::baseline_left);
    spr.setFont(&F13); spr.setTextColor(c565(is_cur ? U.c3 : U.text));
    draw_trunc(nets[i].ssid, 22, y + (is_cur || nets[i].saved ? 17 : 22), 200);
    if (is_cur || nets[i].saved) {
      spr.setFont(&F10); spr.setTextColor(c565(U.muted));
      spr.drawString(is_cur ? "conectada" : "salva", 22, y + 29);
    }
    if (nets[i].lock) wf_lock(262, y + 18, U.muted);
    wf_bars(276, y + 25, nets[i].rssi, is_cur ? U.c3 : U.text);
  }
  if (pages > 1) {                                    // 5ª linha: próxima página
    int y = 44 + WF_ROWS * 39;
    spr.setTextDatum(textdatum_t::baseline_center);
    spr.setFont(&F12B); spr.setTextColor(c565(U.c1));
    char b[40];
    snprintf(b, sizeof(b), "mais redes  (%d/%d)  >", s_wf_page + 1, pages);
    spr.drawString(b, 160, y + 22);
  }
}

// ------- teclado -------
struct WfKey { int16_t x, y, w, h; char code; char label[10]; };
#define WF_KEY_MAX 40
static int wf_layout(WfKey* k) {                     // monta as teclas conforme o modo (letras/símbolos, maiúsculas)
  static const char* L1 = "qwertyuiop"; static const char* L2 = "asdfghjkl"; static const char* L3 = "zxcvbnm";
  static const char* N1 = "1234567890"; static const char* N2 = "-_@.#$%&*"; static const char* N3 = "!?/:;+=";
  const char* r1 = s_wf_sym ? N1 : L1; const char* r2 = s_wf_sym ? N2 : L2; const char* r3 = s_wf_sym ? N3 : L3;
  int n = 0;
  auto add = [&](int x, int y, int w, char code, const char* label) {
    WfKey& q = k[n++]; q.x = x; q.y = y; q.w = w; q.h = 36; q.code = code;
    strncpy(q.label, label, sizeof(q.label) - 1); q.label[sizeof(q.label) - 1] = 0;
  };
  auto ch = [&](char c) -> char { return (!s_wf_sym && s_wf_shift && c >= 'a' && c <= 'z') ? c - 32 : c; };
  char lb[2] = {0, 0};
  for (int i = 0; r1[i]; i++) { lb[0] = ch(r1[i]); add(6 + i * 31, 82, 29, lb[0], lb); }
  for (int i = 0; r2[i]; i++) { lb[0] = ch(r2[i]); add(21 + i * 31, 121, 29, lb[0], lb); }
  add(6, 160, 42, '^', s_wf_sym ? "" : "shift");
  for (int i = 0; r3[i]; i++) { lb[0] = ch(r3[i]); add(52 + i * 31, 160, 29, lb[0], lb); }
  add(271, 160, 43, '\b', "<x");
  add(6, 199, 58, '#', s_wf_sym ? "ABC" : "123");
  add(68, 199, 146, ' ', "espaço");
  add(218, 199, 96, '\n', s_kb_target == 1 ? "Salvar" : "Conectar");
  return n;
}

static void screen_wifi_keys() {
  const uint32_t BG = ui_bg(), CARD = ui_card(), KEY = ui_key();
  spr.fillScreen(c565(BG));
  wf_back_button();
  spr.setTextDatum(textdatum_t::baseline_left);
  bool city = s_kb_target == 1;
  spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString(city ? "Cidade do clima" : "Senha de", 44, 15);
  spr.setFont(&F13); spr.setTextColor(c565(U.text));
  draw_trunc(city ? "digite o nome da cidade" : s_wf_ssid, 44, 31, 266);
  // campo do texto (+ olhinho na senha)
  spr.fillRoundRect(10, 40, 300, 34, 9, c565(CARD));
  const char* buf = kb_buf();
  int len = strlen(buf);
  int tx = 20;
  if (s_wf_show || city) {
    spr.setFont(&F13); spr.setTextColor(c565(U.text));
    const char* p = buf;                                // mostra o fim se não couber
    while (*p && spr.textWidth(p) > 240) p++;
    spr.drawString(p, 20, 62);
    tx = 20 + spr.textWidth(p) + 2;
  } else {
    int shown = len > 24 ? 24 : len;
    for (int i = 0; i < shown; i++) spr.fillCircle(24 + i * 10, 57, 3, c565(U.text));
    tx = 20 + shown * 10;
  }
  if ((millis() / 500) % 2) spr.fillRect(tx, 47, 2, 20, c565(U.c1));   // cursor piscando
  if (len == 0) { spr.setFont(&F11); spr.setTextColor(c565(U.muted)); spr.drawString(city ? "ex.: Porto Alegre" : "digite a senha", 30, 61); }
  if (!city) {                                           // olhinho (mostrar/esconder)
    const int ex = 290, ey = 57;
    spr.drawEllipse(ex, ey, 9, 5, c565(s_wf_show ? U.c3 : U.muted));
    spr.fillCircle(ex, ey, 2, c565(s_wf_show ? U.c3 : U.muted));
    if (!s_wf_show) spr.drawLine(ex - 9, ey + 6, ex + 9, ey - 6, c565(U.muted));
  }
  // teclas
  WfKey k[WF_KEY_MAX];
  int n = wf_layout(k);
  bool hit_on = s_wf_hit >= 0 && millis() - s_wf_hit_at < 150;
  for (int i = 0; i < n; i++) {
    uint32_t bg = KEY;
    if (k[i].code == '\n') bg = U.c1;
    else if (k[i].code == '^' && s_wf_shift && !s_wf_sym) bg = mix(KEY, U.c1, 0.6f);
    if (hit_on && i == s_wf_hit) bg = mix(bg, s_ui_light ? U.c1 : 0xFFFFFF, 0.35f);
    spr.fillRoundRect(k[i].x, k[i].y, k[i].w, k[i].h, 7, c565(bg));
    spr.setTextDatum(textdatum_t::middle_center);
    if (k[i].code == '^') {                              // seta de maiúsculas
      if (s_wf_sym) continue;
      int cx = k[i].x + k[i].w / 2, cy = k[i].y + 18;
      spr.fillTriangle(cx, cy - 8, cx - 8, cy, cx + 8, cy, c565(U.text));
      spr.fillRect(cx - 4, cy, 9, 7, c565(U.text));
    } else if (k[i].code == '\b') {                      // apagar
      int cx = k[i].x + k[i].w / 2, cy = k[i].y + 18;
      spr.fillTriangle(cx - 12, cy, cx - 5, cy - 7, cx - 5, cy + 7, c565(U.text));
      spr.fillRect(cx - 5, cy - 7, 16, 15, c565(U.text));
      spr.drawLine(cx - 1, cy - 3, cx + 6, cy + 4, c565(bg));
      spr.drawLine(cx + 6, cy - 3, cx - 1, cy + 4, c565(bg));
    } else {
      bool word = strlen(k[i].label) > 1;
      spr.setFont(word ? &F12B : &F18);
      spr.setTextColor(c565(k[i].code == '\n' ? 0xFFFFFF : U.text));
      spr.drawString(k[i].label, k[i].x + k[i].w / 2, k[i].y + 18);
    }
  }
}

static void screen_wifi_busy() {
  const uint32_t BG = ui_bg();
  spr.fillScreen(c565(BG));
  int st = s_wf_st;
  spr.setTextDatum(textdatum_t::baseline_center);
  if (st == 0) {
    float a0 = s_tt * 0.15f;                             // arco girando
    for (int i = 0; i < 20; i++) {
      float a = a0 + i * 0.08f;
      spr.fillCircle(160 + cosf(a) * 26, 96 + sinf(a) * 26, 2, cm(BG, U.c2, i / 20.0f));
    }
    spr.setFont(&F18); spr.setTextColor(c565(U.text));
    spr.drawString(s_kb_target == 1 ? "Procurando cidade..." : "Conectando...", 160, 160);
  } else {
    uint32_t col = st == 1 ? 0x1ED760 : U.c2;
    spr.fillCircle(160, 96, 28, cm(BG, col, 0.25f));
    spr.drawCircle(160, 96, 28, c565(col));
    if (st == 1) {                                       // visto
      spr.drawWideLine(147, 97, 156, 106, 3, c565(col));
      spr.drawWideLine(156, 106, 174, 86, 3, c565(col));
    } else {                                             // x
      spr.drawWideLine(150, 86, 170, 106, 3, c565(col));
      spr.drawWideLine(170, 86, 150, 106, 3, c565(col));
    }
    spr.setFont(&F18); spr.setTextColor(c565(U.text));
    spr.drawString(s_wf_msg, 160, 160);
    if (st == 2) { spr.setFont(&F11); spr.setTextColor(c565(U.muted)); spr.drawString("toque para tentar de novo", 160, 182); }
  }
  spr.setFont(&F12); spr.setTextColor(c565(U.muted));
  spr.setTextDatum(textdatum_t::baseline_center);
  draw_trunc(s_kb_target == 1 ? s_kb_city : s_wf_ssid, 160, 205, 260);
}


// ------- tela Configurações -------
#define CFG_SL_X0 92                              // trilho dos volumes (x inicial e final)
#define CFG_SL_X1 266
static const int CFG_SL_Y[2] = {60, 94};          // centro de cada controle (voz, música)
static void cfg_slider(int i, const char* label, int v) {
  int y = CFG_SL_Y[i];
  spr.setTextDatum(textdatum_t::middle_left);
  spr.setFont(&F12B); spr.setTextColor(c565(U.text));
  spr.drawString(label, 14, y);
  spr.fillRoundRect(CFG_SL_X0, y - 3, CFG_SL_X1 - CFG_SL_X0, 6, 3, c565(ui_key()));
  int kx = CFG_SL_X0 + (CFG_SL_X1 - CFG_SL_X0) * v / 100;
  spr.fillRoundRect(CFG_SL_X0, y - 3, kx - CFG_SL_X0 + 1, 6, 3, c565(U.c1));
  spr.fillCircle(kx, y, 9, c565(U.text));
  spr.fillCircle(kx, y, 5, c565(U.c1));
  char b[8]; snprintf(b, sizeof(b), "%d%%", v);
  spr.setTextDatum(textdatum_t::middle_right);
  spr.setFont(&F12); spr.setTextColor(c565(U.muted2));
  spr.drawString(b, 310, y);
}
static void screen_cfg() {
  const uint32_t BG = ui_bg(), CARD = ui_card();
  spr.fillScreen(c565(BG));
  wf_back_button();
  spr.setTextDatum(textdatum_t::baseline_left);
  spr.setFont(&F18); spr.setTextColor(c565(U.text));
  spr.drawString("Configurações", 44, 27);
  cfg_slider(0, "Voz", s_cfg_vv);
  cfg_slider(1, "Música", s_cfg_mv);
  // tema: 3 botões com as cores de cada paleta
  spr.setTextDatum(textdatum_t::middle_left);
  spr.setFont(&F12B); spr.setTextColor(c565(U.text));
  spr.drawString("Tema", 14, 129);
  for (int t = 0; t < N_TEMAS; t++) {
    int x = 96 + t * 72, y = 116;
    const Pal& q = PALS[t];
    uint32_t a = t == 1 ? 0xFFFFFF : q.c1, b2 = t == 1 ? 0xD9D1EE : (t == 2 ? 0x3A3D44 : q.c2);   // Claro: branco; Grafite: cinza
    for (int k = 0; k < 66; k += 2) spr.fillRect(x + k, y, 2, 26, cm(a, b2, k / 65.0f));
    if (t == 2) spr.fillRect(x, y + 22, 66, 4, c565(q.c1));                                       // faixa laranja do Grafite
    if (t == 1 && s_ui_light) spr.drawRoundRect(x, y, 66, 26, 4, c565(0xD9D1EE));
    if (t == s_tema) spr.drawRoundRect(x - 2, y - 2, 70, 30, 7, c565(U.text));
    spr.setTextDatum(textdatum_t::middle_center);
    spr.setFont(&F11); spr.setTextColor(c565(t == 1 ? 0x1E1730 : 0xFFFFFF));
    spr.drawString(TEMA_NOME[t], x + 33, y + 13);
  }
  // cidade do clima
  spr.fillRoundRect(10, 152, 300, 30, 8, c565(CARD));
  spr.setTextDatum(textdatum_t::middle_left);
  spr.setFont(&F12B); spr.setTextColor(c565(U.text));
  spr.drawString("Cidade", 20, 167);
  spr.setTextDatum(textdatum_t::middle_right);
  spr.setFont(&F12); spr.setTextColor(c565(U.c3));
  draw_trunc(s_city, 284, 167, 180);
  spr.setTextColor(c565(U.muted)); spr.drawString(">", 300, 167);
  // diagnóstico + reiniciar
  spr.fillRoundRect(10, 194, 218, 30, 8, c565(CARD));
  spr.setTextDatum(textdatum_t::middle_left);
  spr.setFont(&F12B); spr.setTextColor(c565(U.text));
  spr.drawString("Diagnóstico", 20, 209);
  spr.setTextDatum(textdatum_t::middle_right);
  spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString(s_ab_ver, 202, 209);
  spr.setFont(&F12); spr.drawString(">", 218, 209);
  spr.fillRoundRect(236, 194, 74, 30, 8, c565(mix(BG, U.c2, 0.30f)));
  spr.setTextDatum(textdatum_t::middle_center);
  spr.setFont(&F12B); spr.setTextColor(c565(U.text));
  spr.drawString("Reiniciar", 273, 209);
}
// ------- tela Diagnóstico (Configurações > Diagnóstico): atualiza a cada 1 s -------
static volatile uint32_t s_diag_worst = 0;        // pior quadro da tela nos últimos 30 s
static const char* diag_reset() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "Ligou na energia";
    case ESP_RST_SW:       return "Reinício pelo programa";
    case ESP_RST_PANIC:    return "Travou (erro)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "Travou (watchdog)";
    case ESP_RST_BROWNOUT: return "Queda de tensão";
    case ESP_RST_EXT:      return "Botão de reset";
    default:               return "Desconhecido";
  }
}
static void diag_bar(int x, int y, int w, float used, uint32_t col) {
  spr.fillRoundRect(x, y, w, 5, 2, c565(mix(ui_card(), U.text, 0.12f)));
  int f = (int)(w * (used < 0 ? 0 : used > 1 ? 1 : used));
  if (f > 0) spr.fillRoundRect(x, y, f, 5, 2, c565(col));
}
static void diag_row(int y, const char* lab, const char* val, uint32_t vcol) {
  spr.setTextDatum(textdatum_t::middle_left); spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString(lab, 20, y);
  spr.setTextDatum(textdatum_t::middle_right); spr.setFont(&F12B); spr.setTextColor(c565(vcol));
  spr.drawString(val, 300, y);
}
static void screen_diag() {
  const uint32_t CARD = ui_card();
  spr.fillScreen(c565(ui_bg()));
  wf_back_button();
  spr.setTextDatum(textdatum_t::baseline_left);
  spr.setFont(&F18); spr.setTextColor(c565(U.text));
  spr.drawString("Diagnóstico", 44, 27);
  spr.setTextDatum(textdatum_t::baseline_right);
  spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString(s_ab_ver, 310, 25);
  char b[48];
  // memória
  size_t ps_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM), ps_tot = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  size_t in_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL), in_tot = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
  size_t in_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  spr.fillRoundRect(10, 42, 300, 62, 8, c565(CARD));
  spr.setTextDatum(textdatum_t::baseline_left); spr.setFont(&F12B); spr.setTextColor(c565(U.text));
  spr.drawString("PSRAM", 20, 59);
  spr.drawString("RAM interna", 20, 88);
  spr.setTextDatum(textdatum_t::baseline_right); spr.setFont(&F11); spr.setTextColor(c565(U.muted2));
  snprintf(b, sizeof(b), "%u KB livres de %u MB", (unsigned)(ps_free / 1024), (unsigned)((ps_tot + 524288) / 1048576));
  spr.drawString(b, 300, 59);
  snprintf(b, sizeof(b), "%u KB livres  ·  mín %u", (unsigned)(in_free / 1024), (unsigned)(in_min / 1024));
  spr.drawString(b, 300, 88);
  diag_bar(20, 64, 280, ps_tot ? 1.0f - (float)ps_free / ps_tot : 0, U.c1);
  diag_bar(20, 93, 280, in_tot ? 1.0f - (float)in_free / in_tot : 0, U.c3);
  // Wi-Fi
  spr.fillRoundRect(10, 110, 146, 56, 8, c565(CARD));
  bool on = WiFi.status() == WL_CONNECTED;
  int rssi = on ? WiFi.RSSI() : 0;
  spr.setTextDatum(textdatum_t::baseline_left); spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  snprintf(b, sizeof(b), "Wi-Fi  ·  %s", on ? WiFi.SSID().c_str() : "desconectado");
  draw_trunc(b, 20, 124, 128);
  spr.setFont(&F18); spr.setTextColor(c565(U.text));
  if (on) snprintf(b, sizeof(b), "%d dBm", rssi); else snprintf(b, sizeof(b), "--");
  spr.drawString(b, 20, 145);
  if (on) {
    spr.setFont(&F18); int w = spr.textWidth(b);
    const char* q = rssi >= -60 ? "ótimo" : rssi >= -70 ? "bom" : rssi >= -80 ? "fraco" : "ruim";
    spr.setFont(&F11); spr.setTextColor(c565(rssi >= -70 ? U.c3 : U.c2));
    spr.drawString(q, 26 + w, 145);
  }
  spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString(on ? WiFi.localIP().toString().c_str() : "", 20, 160);
  // chip
  spr.fillRoundRect(164, 110, 146, 56, 8, c565(CARD));
  spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString("Chip", 174, 124);
  float tc = temperatureRead();
  snprintf(b, sizeof(b), "%d °C", (int)lroundf(tc));
  spr.setFont(&F18); spr.setTextColor(c565(tc >= 70 ? U.c2 : U.text));
  spr.drawString(b, 174, 145);
  snprintf(b, sizeof(b), "%u MHz  ·  2 núcleos", (unsigned)getCpuFrequencyMhz());
  spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString(b, 174, 160);
  // tempo ligada, último reinício, pior quadro
  spr.fillRoundRect(10, 172, 300, 58, 8, c565(CARD));
  uint32_t s = millis() / 1000;
  if (s >= 86400) snprintf(b, sizeof(b), "%u d %u h", (unsigned)(s / 86400), (unsigned)(s % 86400 / 3600));
  else if (s >= 3600) snprintf(b, sizeof(b), "%u h %u min", (unsigned)(s / 3600), (unsigned)(s % 3600 / 60));
  else snprintf(b, sizeof(b), "%u min %u s", (unsigned)(s / 60), (unsigned)(s % 60));
  diag_row(184, "Ligada há", b, U.text);
  esp_reset_reason_t rr = esp_reset_reason();
  bool ruim = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT || rr == ESP_RST_BROWNOUT;
  diag_row(201, "Último reinício", diag_reset(), ruim ? U.c2 : U.text);
  snprintf(b, sizeof(b), "%u ms", (unsigned)s_diag_worst);
  diag_row(218, "Pior quadro da tela", b, U.text);
}
// Arrasto nos volumes (chamado a cada quadro com o dedo na tela). Devolve true se mudou.
static int s_cfg_drag = -1;
static bool s_cfg_vol_pending = false;
static bool cfg_drag(int x, int y, bool first) {
  if (first) {
    s_cfg_drag = -1;
    for (int i = 0; i < 2; i++) if (y > CFG_SL_Y[i] - 16 && y < CFG_SL_Y[i] + 16 && x >= CFG_SL_X0 - 14) s_cfg_drag = i;
  }
  if (s_cfg_drag < 0) return false;
  int v = (x - CFG_SL_X0) * 100 / (CFG_SL_X1 - CFG_SL_X0);
  v = v < 0 ? 0 : (v > 100 ? 100 : v);
  v = (v + 2) / 5 * 5;                                  // passos de 5%
  volatile int& dst = s_cfg_drag == 0 ? s_cfg_vv : s_cfg_mv;
  if (dst == v) return false;
  dst = v;
  s_wf_dirty = true;
  return true;
}
static void cfg_open() { s_kb_target = 0; s_wf_mode = WF_CFG; s_wf_dirty = true; }

void display_set_settings(int voz, int musica, int tema, const char* cidade) {
  s_cfg_vv = voz; s_cfg_mv = musica;
  if (tema >= 0 && tema < N_TEMAS && tema != s_tema) s_tema_req = tema;
  if (cidade) display_set_city(cidade);
}
void display_set_about(const char* ver, const char* ip, const char* ssid, int rssi) {
  strncpy(s_ab_ver, ver ? ver : "", sizeof(s_ab_ver) - 1);
  strncpy(s_ab_ip, ip ? ip : "", sizeof(s_ab_ip) - 1);
  strncpy(s_ab_ssid, ssid ? ssid : "", sizeof(s_ab_ssid) - 1);
  s_ab_rssi = rssi;
  if (s_wf_mode == WF_CFG) s_wf_dirty = true;
}
void display_get_settings(int* voz, int* musica, int* tema) {
  if (voz) *voz = s_cfg_vv;
  if (musica) *musica = s_cfg_mv;
  if (tema) *tema = s_tema_req >= 0 ? s_tema_req : s_tema;
}

// ------- tela Microfone -------
static void screen_mic() {
  const uint32_t BG = ui_bg();
  spr.fillScreen(c565(BG));
  wf_back_button();
  spr.setTextDatum(textdatum_t::baseline_left);
  spr.setFont(&F18); spr.setTextColor(c565(U.text));
  spr.drawString("Microfone", 44, 27);
  bool mu = s_mic_muted;
  uint32_t col = mu ? U.c2 : U.c1;
  if (!mu) {                                            // ligado: anel "respirando" em volta
    float b = 0.5f + 0.5f * sinf(s_tt * 0.08f);
    spr.fillCircle(160, 100, 52 + (int)(b * 5), cm(BG, col, 0.10f + 0.08f * b));
  }
  spr.fillCircle(160, 100, 48, cm(BG, col, 0.24f));
  spr.drawCircle(160, 100, 48, c565(col));
  icon_mic(160, 100, 2.8f, c565(mu ? U.c2 : U.text), mu, c565(U.c2));
  spr.setTextDatum(textdatum_t::baseline_center);
  spr.setFont(&F18); spr.setTextColor(c565(U.text));
  spr.drawString(mu ? "Microfone desligado" : "Microfone ligado", 160, 172);
  spr.setFont(&F11); spr.setTextColor(c565(U.muted));
  spr.drawString(mu ? "A Voyager não ouve nada até você ligar de novo" : "A Voyager está ouvindo a palavra \"Voyager\"", 160, 190);
  spr.fillRoundRect(70, 200, 180, 32, 10, c565(mu ? U.c1 : mix(BG, U.c2, 0.55f)));
  spr.setTextDatum(textdatum_t::middle_center);
  spr.setFont(&F12B); spr.setTextColor(c565(0xFFFFFF));
  spr.drawString(mu ? "Ligar microfone" : "Desligar microfone", 160, 216);
}
bool display_mic_muted() { return s_mic_muted; }
void display_set_mic_muted(bool m) { s_mic_muted = m; s_wf_dirty = true; }

static void wf_open() {
  s_kb_target = 0;
  s_wf_mode = WF_LIST; s_wf_page = 0; s_wf_scanning = true; s_wf_req = 'S'; s_wf_dirty = true;
}
static void wf_close() { s_wf_mode = WF_OFF; s_wf_dirty = true; memset(s_wf_pass, 0, sizeof(s_wf_pass)); }

static void wf_tap(int x, int y) {
  int mode = s_wf_mode;
  if (mode == WF_BUSY) {
    if (s_wf_st == 2) { s_wf_mode = WF_KEYS; s_wf_dirty = true; }   // falhou: volta ao teclado com a senha
    return;
  }
  bool back = near_pt(x, y, WX_BACK_X, WX_BACK_Y, 34) || (x < 60 && y < 40);
  if (mode == WF_LIST) {
    if (back) { wf_close(); TLOG("[TOQUE] Wi-Fi: fecha\n"); return; }
    if (near_pt(x, y, 296, 20, 30)) { s_wf_scanning = true; s_wf_req = 'S'; s_wf_dirty = true; TLOG("[TOQUE] Wi-Fi: buscar de novo\n"); return; }
    if (s_wf_scanning || y < 44) return;
    int r = (y - 44) / 39;
    int n = s_wf_n, pages = (n + WF_ROWS - 1) / WF_ROWS;
    if (r >= WF_ROWS) { if (pages > 1) { s_wf_page = (s_wf_page + 1) % pages; s_wf_dirty = true; } return; }
    int i = s_wf_page * WF_ROWS + r;
    if (i >= n) return;
    WfNet net;
    portENTER_CRITICAL(&s_wf_mux); net = s_wf_nets[i]; portEXIT_CRITICAL(&s_wf_mux);
    strncpy(s_wf_ssid, net.ssid, sizeof(s_wf_ssid));
    TLOG("[TOQUE] Wi-Fi: rede \"%s\"\n", net.ssid);
    if (s_wf_cur[0] && strcmp(net.ssid, s_wf_cur) == 0) return;          // já conectada
    if (!net.lock || net.saved) {                                         // aberta ou salva: conecta direto
      s_wf_pass[0] = net.lock ? '\x01' : 0; s_wf_pass[1] = 0;            // \x01 = usar a senha salva
      s_wf_st = 0; s_wf_mode = WF_BUSY; s_wf_req = 'C'; s_wf_dirty = true;
      return;
    }
    memset(s_wf_pass, 0, sizeof(s_wf_pass));
    s_wf_shift = s_wf_sym = s_wf_show = false;
    s_wf_mode = WF_KEYS; s_wf_dirty = true;
    return;
  }
  if (mode == WF_DIAG) {
    if (back) { s_wf_mode = WF_CFG; s_wf_dirty = true; }
    return;
  }
  if (mode == WF_MIC) {
    if (back) { wf_close(); return; }
    if (near_pt(x, y, 160, 100, 60) || (y >= 194 && x >= 60 && x < 260)) {
      s_mic_muted = !s_mic_muted; s_wf_dirty = true;
      TLOG("[TOQUE] Microfone %s\n", s_mic_muted ? "DESLIGADO" : "ligado");
    }
    return;
  }
  if (mode == WF_CFG) {
    if (back) { wf_close(); TLOG("[TOQUE] Config: fecha\n"); return; }
    if (y >= 112 && y < 146) {                          // tema: 3 botões
      for (int t = 0; t < N_TEMAS; t++)
        if (x >= 96 + t * 72 && x < 96 + t * 72 + 66 && t != s_tema) {
          s_tema_req = t; s_wf_req = 'T'; s_wf_dirty = true;
          TLOG("[TOQUE] Config: tema %s\n", TEMA_NOME[t]);
        }
      return;
    }
    if (y >= 150 && y < 182) {                          // cidade: abre o teclado
      s_kb_target = 1;
      strncpy(s_kb_city, s_city, sizeof(s_kb_city) - 1); s_kb_city[sizeof(s_kb_city) - 1] = 0;
      s_wf_shift = s_wf_sym = false;
      s_wf_mode = WF_KEYS; s_wf_dirty = true;
      return;
    }
    if (y >= 192 && x >= 230) { s_wf_req = 'R'; TLOG("[TOQUE] Config: reiniciar\n"); return; }
    if (y >= 190 && x < 228) { s_wf_mode = WF_DIAG; s_wf_dirty = true; TLOG("[TOQUE] Config: diagnóstico\n"); return; }
    return;                                             // volumes: tratados no arrasto (cfg_drag)
  }
  if (mode == WF_KEYS) {
    if (back) { s_wf_mode = s_kb_target == 1 ? WF_CFG : WF_LIST; s_wf_dirty = true; return; }
    if (s_kb_target == 0 && y >= 40 && y < 76 && x >= 266) { s_wf_show = !s_wf_show; s_wf_dirty = true; return; }   // olhinho
    WfKey k[WF_KEY_MAX];
    int n = wf_layout(k);
    for (int i = 0; i < n; i++) {
      if (x < k[i].x - 1 || x > k[i].x + k[i].w + 1 || y < k[i].y - 2 || y > k[i].y + k[i].h + 2) continue;
      s_wf_hit = i; s_wf_hit_at = millis(); s_wf_dirty = true;
      char c = k[i].code;
      char* b = kb_buf();
      size_t len = strlen(b);
      if (c == '^') { if (!s_wf_sym) s_wf_shift = !s_wf_shift; }
      else if (c == '#') { s_wf_sym = !s_wf_sym; }
      else if (c == '\b') { if (len) b[len - 1] = 0; }
      else if (c == '\n') {
        if (len == 0) return;
        if (s_kb_target == 1) {
          TLOG("[TOQUE] Config: cidade \"%s\"\n", s_kb_city);
          s_wf_st = 0; s_wf_mode = WF_BUSY; s_wf_req = 'G';
        } else {
          TLOG("[TOQUE] Wi-Fi: conectar em \"%s\" (senha com %u caracteres)\n", s_wf_ssid, (unsigned)len);
          s_wf_st = 0; s_wf_mode = WF_BUSY; s_wf_req = 'C';
        }
      } else if (len < kb_cap() - 1) {
        b[len] = c; b[len + 1] = 0;
        if (s_kb_target == 1 && s_wf_shift && len == 0) s_wf_shift = false;   // cidade: maiúscula só na 1ª letra
      }
      return;
    }
  }
}

// ---- interface com o main.cpp ----
bool display_wifi_open() { return s_wf_mode != WF_OFF; }
char display_take_wifi_req(char* ssid, size_t ssz, char* pass, size_t psz) {
  char r = s_wf_req;
  if (!r) return 0;
  s_wf_req = 0;
  if (ssid && ssz) { strncpy(ssid, r == 'G' ? s_kb_city : s_wf_ssid, ssz - 1); ssid[ssz - 1] = 0; }
  if (pass && psz) { strncpy(pass, s_wf_pass, psz - 1); pass[psz - 1] = 0; }
  return r;
}
void display_set_wifi_list(const char (*ssids)[33], const int8_t* rssi, const bool* lock, const bool* saved, int n, const char* cur) {
  if (n > WF_MAX_NETS) n = WF_MAX_NETS;
  portENTER_CRITICAL(&s_wf_mux);
  for (int i = 0; i < n; i++) {
    strncpy(s_wf_nets[i].ssid, ssids[i], 32); s_wf_nets[i].ssid[32] = 0;
    s_wf_nets[i].rssi = rssi[i]; s_wf_nets[i].lock = lock[i]; s_wf_nets[i].saved = saved[i];
  }
  s_wf_n = n;
  strncpy(s_wf_cur, cur ? cur : "", 32); s_wf_cur[32] = 0;
  portEXIT_CRITICAL(&s_wf_mux);
  s_wf_scanning = false; s_wf_dirty = true;
}
void display_set_wifi_status(int st, const char* msg) {
  strncpy(s_wf_msg, msg ? msg : "", sizeof(s_wf_msg) - 1); s_wf_msg[sizeof(s_wf_msg) - 1] = 0;
  s_wf_st = st; s_wf_st_at = millis(); s_wf_dirty = true;
  if (st == 1) memset(s_wf_pass, 0, sizeof(s_wf_pass));
}

static void handle_tap(int x, int y, bool on_weather, bool on_music) {
  if (s_wf_mode != WF_OFF) { wf_tap(x, y); return; }   // telas de Wi-Fi
  if (on_weather) {                                     // tela Clima: o botão voltar (canto de cima à esquerda) fecha
    // No lado esquerdo o eixo vertical do touch lê errado (y passa de 1000), então vale qualquer toque na
    // faixa esquerda (x < 70): ali só há o botão voltar e o ícone do tempo.
    s_wx_until = millis() + 60000;                      // mexeu: fica aberta mais 1 min
    s_wx_dirty = true;
    bool back = near_pt(x, y, WX_BACK_X, WX_BACK_Y, 34) || (x < 70 && y < 44);
    if (s_wx_det >= 0) {                                // detalhe do dia: qualquer toque à esquerda volta
      if (back || x < 70) { s_wx_det = -1; s_wx_page = s_wx_from; TLOG("[TOQUE] Clima: volta do detalhe\n"); }
      return;
    }
    if (s_wx_page == 1) {                               // Próximos dias: voltar ou escolher um dia
      if (back) { s_wx_page = 0; TLOG("[TOQUE] Clima: volta dos próximos dias\n"); return; }
      int i = (y - 43) / 37;
      if (y >= 43 && i >= 0 && i < 5 && i < s_wxd_n) { s_wx_det = i; s_wx_from = 1; TLOG("[TOQUE] Clima: detalhe do dia %d\n", i); }
      return;
    }
    if (back || (x < 70 && y > 200)) { s_wx_until = millis(); TLOG("[TOQUE] (%d,%d) voltar: fecha a tela Clima\n", x, y); return; }
    if (y >= 124 && y < 150) { s_wx_page = 1; TLOG("[TOQUE] Clima: próximos dias\n"); return; }   // "Próximos dias ›"
    if ((y >= 150 || (y < 110 && x < 230)) && s_wxd_n > 0) { s_wx_det = 0; s_wx_from = 0; TLOG("[TOQUE] Clima: detalhe de hoje\n"); }
    return;
  }
  if (s_state != UI_IDLE) return;                       // ouvindo/falando: o toque não faz nada
  if (on_music) {
    if (x < COV) {                                      // ‹ ou qualquer toque na capa: volta ao início (música continua)
      s_mu_hide = true;
      TLOG("[TOQUE] (%d,%d) música: volta ao início (a música continua)\n", x, y);
      return;
    }
    const int cx = 280;                                 // mesmos centros dos botões desenhados
    char c = near_pt(x, y, cx, 58, 30) ? 'P' : near_pt(x, y, cx, 120, 34) ? 'T' : near_pt(x, y, cx, 182, 30) ? 'N' : 0;
    TLOG("[TOQUE] (%d,%d) música: %s\n", x, y, c == 'P' ? "anterior" : c == 'T' ? "tocar/pausar" : c == 'N' ? "próxima" : "nada");
    if (c == 'P') s_cov_dir = -1; else if (c == 'N') s_cov_dir = 1;   // direção da capa deslizando
    if (c) s_touch_cmd = c;
    return;
  }
  if (s_mu_hide && music_on() && x >= MU_CHIP_X - 12 && x < MU_CHIP_X + 66 && y < MU_CHIP_Y + 36) {   // equalizador: abre o player
    s_mu_hide = false; s_mu_dirty = true;
    TLOG("[TOQUE] (%d,%d) abre o player de música\n", x, y);
    return;
  }
  if (x < 220 && y >= 190 && ag_has_line()) {   // rodapé (data / próximo compromisso): abre a Agenda
    ag_open(); TLOG("[TOQUE] (%d,%d) abre a Agenda\n", x, y);
    return;
  }
  if (x >= 220 && y >= 165) {                           // temperatura / cidade no canto de baixo à direita
    if (s_ndays > 0) { display_show_weather(60000); TLOG("[TOQUE] (%d,%d) abre a tela Clima\n", x, y); }   // fecha pelo botão voltar (ou sozinha em 1 min)
    else TLOG("[TOQUE] (%d,%d) Clima: previsão ainda não chegou\n", x, y);
    return;
  }
  if (y <= 46 && x >= ICON_X[0] - 17) {               // ícones do canto: a área de cada um vai até a metade do vizinho
    int i = x < ICON_X[0] + 17 ? 0 : (x < ICON_X[1] + 17 ? 1 : 2);
    static const char* const NOME[3] = {"Configurações", "Wi-Fi", "Microfone"};
    TLOG("[TOQUE] (%d,%d) abre %s\n", x, y, NOME[i]);
    if (i == 0) cfg_open();
    else if (i == 1) wf_open();
    else { s_kb_target = 0; s_wf_mode = WF_MIC; s_wf_dirty = true; }
    return;
  }
  if ((x < 140 && y < 60) || (x < 60 && y > 240)) {      // toque na hora: demo da troca de clima (toque de novo para parar)
    s_demo_t0 = s_demo_t0 ? 0 : (millis() | 1);
    Serial.printf("[TELA] Demo do clima %s\n", s_demo_t0 ? "começou (8 s por etapa)" : "parou");
    return;
  }
  TLOG("[TOQUE] (%d,%d)\n", x, y);
}

char display_take_touch_cmd() { char c = s_touch_cmd; s_touch_cmd = 0; return c; }

// ---------------------------- tarefa ---------------------------------
static void display_task(void*) {
  uint32_t last_log = 0, worst = 0;
  UiState prev = UI_IDLE;
  bool prev_music = false, prev_weather = false;
  for (;;) {
    uint32_t t0 = millis();
    s_tt = t0 / 40.0f;
    {                                                   // touch: um toque = uma ação (ao encostar)
      static bool was_down = false;
      static uint32_t last_tap = 0;
      // Converte o valor bruto do XPT2046 direto para a tela (rotação 3), com a calibração medida em 03/12:
      // bruto "y" 3900 (esquerda) -> 0 (direita); bruto "x" 3930 (em cima) -> 270 (embaixo).
      // (a calibração da LovyanGFX não aceita eixo invertido, por isso a conta fica aqui)
      lgfx::touch_point_t rp;
      bool down = tft.getTouchRaw(&rp, 1) > 0;
      int32_t tx = 0, ty = 0;
      if (down) {
        tx = (TOUCH_RAW_LEFT - rp.y) * 320 / (TOUCH_RAW_LEFT - TOUCH_RAW_RIGHT);
        ty = (TOUCH_RAW_TOP - rp.x) * 240 / (TOUCH_RAW_TOP - TOUCH_RAW_BOTTOM);
        tx = tx < 0 ? 0 : (tx > 319 ? 319 : tx);
        ty = ty < 0 ? 0 : (ty > 239 ? 239 : ty);
      }
      static uint32_t down_since = 0, last_diag = 0;
      if (down && !was_down) down_since = t0;
      if (down && t0 - down_since > 3000 && t0 - last_diag > 5000) {   // diagnóstico: "apertado" sem ninguém tocar
        last_diag = t0;
        TLOG("[TOQUE] parece sempre apertado em (%d,%d); T_IRQ=%d (1 = solto)\n", (int)tx, (int)ty, digitalRead(TOUCH_IRQ));
      }
      bool ag_on = s_state == UI_IDLE && s_wf_mode == WF_OFF && ag_active();
      if (ag_on) ag_touch(down, was_down, (int)tx, (int)ty);   // Agenda: arrastar para rolar
      if (down && s_wf_mode == WF_CFG && cfg_drag((int)tx, (int)ty, !was_down)) s_cfg_vol_pending = true;   // arrastar os volumes
      if (!down && was_down && s_cfg_vol_pending) { s_cfg_vol_pending = false; s_wf_req = 'V'; }   // soltou: aplica
      if (!ag_on && down && !was_down && t0 - last_tap > 400) {   // 400 ms: a tela resistiva "pica" ao encostar
        last_tap = t0;
        TLOG("[TOQUE] bruto %d, %d -> ", (int)rp.x, (int)rp.y);
        handle_tap((int)tx, (int)ty, prev_weather, prev_music);
      }
      was_down = down;
    }
    float target = s_level;
    s_lvl += (target - s_lvl) * (target > s_lvl ? 0.6f : 0.25f);   // sobe rápido, desce suave
    UiState st = s_state;
    if (s_tema_req >= 0) {                              // troca de tema: novas cores e fundos redesenhados
      int t = s_tema_req; s_tema_req = -1;
      if (t >= 0 && t < N_TEMAS) {
        s_tema = t; apply_theme(t);
        build_backgrounds();
        s_spk_init = false;
        s_wx_dirty = s_mu_dirty = s_wf_dirty = true;
      }
    }
    cover_update();
    if (st == UI_IDLE && s_wf_mode != WF_OFF) {          // telas de Wi-Fi (a wake word fica pausada)
      static uint32_t last_wf = 0;
      int md = s_wf_mode;
      bool anim = (md == WF_LIST && s_wf_scanning) || (md == WF_BUSY && s_wf_st == 0) || (md == WF_MIC && !s_mic_muted);
      uint32_t per = anim ? 50 : (md == WF_KEYS ? 250 : 1000);   // teclado: cursor piscando
      if (!s_wf_dirty && millis() - last_wf < per) { vTaskDelay(pdMS_TO_TICKS(15)); continue; }
      s_wf_dirty = false;
      last_wf = millis();
      if (md == WF_LIST) screen_wifi_list();
      else if (md == WF_KEYS) screen_wifi_keys();
      else if (md == WF_CFG) screen_cfg();
      else if (md == WF_MIC) screen_mic();
      else if (md == WF_DIAG) screen_diag();
      else screen_wifi_busy();
      spr.pushSprite(0, 0);
      if (md == WF_BUSY && s_wf_st == 1 && millis() - s_wf_st_at > 1800) {   // deu certo
        if (s_kb_target == 1) { s_wf_mode = WF_CFG; s_wf_dirty = true; }    // cidade: volta às Configurações
        else wf_close();                                                    // Wi-Fi: volta ao repouso
      }
      prev_weather = prev_music = false;
      prev = st;
      continue;
    }
    ag_take_new();
    if (st == UI_IDLE && ag_active()) {                // tela Agenda: redesenha ao rolar ou quando chegam dados
      static uint32_t last_ag = 0;
      bool moving = s_ag_drag || fabsf(s_ag_v) > 0.3f;
      if (!s_ag_drag && moving) { s_ag_sc += s_ag_v; s_ag_v *= 0.9f; s_ag_dirty = true; }
      if (!s_ag_dirty && millis() - last_ag < 5000) { vTaskDelay(pdMS_TO_TICKS(moving ? 10 : 20)); prev = st; continue; }
      s_ag_dirty = false; last_ag = millis();
      wx_free();
      screen_agenda();
      spr.pushSprite(0, 0);
      prev_weather = prev_music = false;
      prev = st;
      uint32_t dta = millis() - t0;
      vTaskDelay(pdMS_TO_TICKS(dta < 25 ? 25 - dta : 2));
      continue;
    }
    bool weather = (st == UI_IDLE) && weather_active();   // clima só depois da fala (falando = ondas)
    if (weather) {                                      // tela Clima parada: redesenha só quando muda
      static uint32_t last_wx_draw = 0;
      static int last_q = -1;
      static uint32_t last_frame = 0;
      SkyPos sp = wx_sky_pos();                        // nuvens sempre para a direita (suave, 1/256 px)
      int q = sp.q1 * 256 + sp.a;
      bool vchg = prev_weather && wx_variant() != s_wx_var;   // mudou o céu (passo do pôr/nascer do sol, clima)
      bool full = !prev_weather || s_wx_dirty || millis() - last_wx_draw >= 10000 || vchg;
      if (!full) {
        if (s_wx_band > 0 && s_frame_ok && q != last_q && millis() - last_frame >= 50) {   // até ~20 quadros/s
          uint32_t t0 = millis();
          last_frame = t0; last_q = q;
          wx_sky_frame(sp);
          static uint32_t slow = 0;                    // mede o quadro (log a cada 30 s)
          uint32_t dt = millis() - t0; if (dt > slow) slow = dt;
          static uint32_t lg = 0; if (millis() - lg > 30000) { lg = millis(); TLOG("[TELA] nuvens: quadro mais lento %u ms\n", (unsigned)slow); slow = 0; }
        }
        vTaskDelay(pdMS_TO_TICKS(8));                  // sempre devolve a CPU (o watchdog precisa da tarefa ociosa)
        continue;
      }
      last_wx_draw = millis(); last_q = q;
      s_wx_dirty = false;
      prev_weather = true;
      uint16_t* old = nullptr;                         // troca de céu: guarda o quadro atual para fundir (~0,6 s)
      if (vchg && ESP.getFreePsram() > 320 * 1024) {
        old = (uint16_t*)ps_malloc(320 * 240 * 2);
        if (old) memcpy(old, spr.getBuffer(), 320 * 240 * 2);
      }
      if (s_wx_det >= 0 && s_wx_det < s_wxd_n) screen_weather_day(s_wx_det); else if (s_wx_page == 1) screen_weather_days(); else screen_weather();
      wx_capture();
      if (old) {
        static uint16_t line[320];
        const uint16_t* nw = (const uint16_t*)spr.getBuffer();
        for (int k = 1; k < 12; k++) {
          int a = k * 256 / 12;
          tft.startWrite();
          for (int y = 0; y < 240; y++) {
            const uint16_t* o = old + y * 320; const uint16_t* n = nw + y * 320;
            for (int x = 0; x < 320; x++) line[x] = mix565s(o[x], n[x], a);
            tft.pushImage(0, y, 320, 1, (lgfx::swap565_t*)line);
          }
          tft.endWrite();
          vTaskDelay(pdMS_TO_TICKS(4));
        }
        free(old);
      }
      spr.pushSprite(0, 0);
      prev = st;
      continue;
    }
    wx_free();                                          // fora do Clima: memória de volta
    prev_weather = false;
    bool music = (st == UI_IDLE && music_active());
    if (music) {                                        // tela parada: só redesenha quando muda (ou 2x/s pelo progresso)
      static uint32_t last_draw = 0;
      if (prev_music && !s_mu_dirty && !cover_fading() && millis() - last_draw < 500) { vTaskDelay(pdMS_TO_TICKS(40)); continue; }
      if (prev_music && !s_mu_dirty && cover_fading()) {   // transição da capa: só o quadro da capa vai para a tela
        {
          MusicInfo m;
          portENTER_CRITICAL(&s_mu_mux); m = s_mu; portEXIT_CRITICAL(&s_mu_mux);
          uint32_t pos = m.pos + (m.playing ? millis() - m.at : 0);
          if (m.dur && pos > m.dur) pos = m.dur;
          music_cover_layer(m, pos);                       // capa + faixa do nome + ‹ (só esse quadro vai para a tela)
        }
        tft.setClipRect(0, 0, COV, COV);
        spr.pushSprite(0, 0);
        tft.clearClipRect();
        uint32_t dtc = millis() - t0;
        vTaskDelay(pdMS_TO_TICKS(dtc < 16 ? 16 - dtc : 1));
        continue;
      }
      last_draw = millis();
      s_mu_dirty = false;
    }
    prev_music = music;
    {                                                   // repouso: a tela passa na frente do clima/capa baixando (sem engasgo);
      static UBaseType_t pr = 1;                        // conversa: volta a 1 para não atrasar a conexão com o Gemini
      UBaseType_t want = (st == UI_IDLE) ? 2 : 1;
      if (want != pr) { vTaskPrioritySet(nullptr, want); pr = want; }
    }
    bool band = (st == UI_SPEAK && prev == UI_SPEAK && s_bg_ok);   // só a faixa das ondas muda
    switch (st) {
      case UI_LISTEN: screen_listen(false); break;
      case UI_THINK:  screen_listen(true); break;
      case UI_SPEAK:  screen_speak(band); break;
      default:        if (music) { s_idle_fast = false; screen_music(); } else screen_idle(); break;
    }
    if (band) {
      tft.setClipRect(0, SPK_Y0, 320, SPK_Y1 - SPK_Y0);
      spr.pushSprite(0, 0);
      tft.clearClipRect();
    } else spr.pushSprite(0, 0);
    prev = st;
    s_t++;
    uint32_t dt = millis() - t0;
    if (dt > worst) worst = dt;
    if (millis() - last_log > 30000) {                  // diagnóstico: tempo do pior quadro
      last_log = millis();
      TLOG("[TELA] pior quadro nos últimos 30 s: %u ms\n", (unsigned)worst);
      s_diag_worst = worst;
      worst = 0;
    }
    // Tela inicial: 20 quadros/s bastam (planeta, estrelas e lua são lentos); ouvindo/falando: 30 quadros/s.
    // Menos quadros = menos SPI e PSRAM ocupados, sobra mais para o Wi-Fi, o áudio e a wake word.
    uint32_t period = (st == UI_IDLE) ? (s_idle_fast ? 33 : 50) : 33;
    vTaskDelay(pdMS_TO_TICKS(dt < period ? period - dt : 5));
  }
}

bool display_init() {
  if (!tft.init()) { Serial.println("[TELA] Falha ao iniciar a tela."); return false; }
  Serial.printf("[TELA] Driver %s, cores %s.\n", TFT_DRIVER == 1 ? "ST7789" : "ILI9341", TFT_INVERT ? "invertidas" : "normais");
  pinMode(TOUCH_IRQ, INPUT_PULLUP);                    // T_IRQ solto (sem pull-up) = "sempre apertado" (toque fantasma)
  tft.setRotation(TFT_ROTATION);                        // paisagem 320x240
  tft.fillScreen(0);
  spr.setPsram(true);
  spr.setColorDepth(16);
  if (!spr.createSprite(320, 240)) { Serial.println("[TELA] Sem memória para o sprite."); return false; }
  init_stars();
  load_fonts();
  s_ag = (AgItem*)ps_calloc(AG_MAX, sizeof(AgItem));      // Agenda: ~7 KB cada, na PSRAM
  s_ag_in = (AgItem*)ps_calloc(AG_MAX, sizeof(AgItem));
  build_backgrounds();
  planet_geo_init();                                    // repouso: geometria do planeta (a textura já vem pronta na flash)
  s_ok = true;
  xTaskCreatePinnedToCore(display_task, "tela", 8192, nullptr, 1, nullptr, 0);
  Serial.println("[TELA] Tela pronta (320x240).");
  return true;
}

void display_set_state(UiState s) { s_state = s; if (s == UI_IDLE || s == UI_THINK) s_level = 0; }
void display_set_level(float level) { s_level = level < 0 ? 0 : (level > 1 ? 1 : level); }
void display_set_weather(int temp, const char* desc) {
  s_temp = temp;
  if (!desc) desc = "";
  if (strncmp(desc, "com ", 4) == 0) desc += 4;          // "com garoa" -> "garoa"
  if (strcmp(desc, "céu predominantemente limpo") == 0) desc = "quase limpo";
  else if (strcmp(desc, "parcialmente nublado") == 0) desc = "meio nublado";
  else if (strcmp(desc, "tempo indefinido") == 0) desc = "";
  strncpy(s_desc, desc, sizeof(s_desc) - 1);
  s_desc[sizeof(s_desc) - 1] = 0;
}
void display_set_city(const char* city) {
  strncpy(s_city, city ? city : "", sizeof(s_city) - 1);
  s_city[sizeof(s_city) - 1] = 0;
}
void display_set_music(const char* title, const char* artist, const char* album,
                       bool playing, uint32_t dur_ms, uint32_t pos_ms, bool connected) {
  portENTER_CRITICAL(&s_mu_mux);
  strncpy(s_mu.title, title ? title : "", 95);   s_mu.title[95] = 0;
  strncpy(s_mu.artist, artist ? artist : "", 95); s_mu.artist[95] = 0;
  strncpy(s_mu.album, album ? album : "", 95);   s_mu.album[95] = 0;
  s_mu.playing = playing; s_mu.conn = connected;
  s_mu.dur = dur_ms; s_mu.pos = pos_ms; s_mu.at = millis();
  portEXIT_CRITICAL(&s_mu_mux);
  if (playing) s_mu_last_play = millis();
  s_mu_dirty = true;
}
void display_set_cover(const uint8_t* jpg, size_t len) {
  for (int i = 0; i < 50 && s_cover_new; i++) delay(10);   // espera a tela usar a capa anterior
  if (len && jpg) {
    if (!s_cover_jpg) s_cover_jpg = (uint8_t*)ps_malloc(COVER_BUF_MAX);
    if (!s_cover_jpg || len > COVER_BUF_MAX) len = 0;
    else memcpy(s_cover_jpg, jpg, len);
  }
  s_cover_len = len;
  s_cover_new = true;
}
void display_set_forecast(int code, int tmax, int tmin, int pop, const WxDay* days, int n) {
  s_wcode = code; s_tmax = tmax; s_tmin = tmin; s_pop = pop;
  if (n > 4) n = 4;
  for (int i = 0; i < n; i++) s_days[i] = days[i];
  s_ndays = n;
  s_wx_dirty = true;
}
void display_show_weather(uint32_t ms) { s_ag_until = millis(); s_wx_until = millis() + ms; s_wx_det = -1; s_wx_page = 0; s_wx_dirty = true; }
void display_set_wx_hours(const WxHour* h, int n, int feels, const char* resumo) {
  if (n > 6) n = 6;
  for (int i = 0; i < n; i++) {
    snprintf(s_wxh[i].lb, sizeof(s_wxh[i].lb), "%s", h[i].lb);
    s_wxh[i].t = h[i].t; s_wxh[i].pop = h[i].pop; s_wxh[i].code = h[i].code; s_wxh[i].kind = h[i].kind; s_wxh[i].night = h[i].night;
  }
  s_wxh_n = n; s_feels = feels;
  snprintf(s_wx_sum, sizeof(s_wx_sum), "%s", resumo ? resumo : "");
  s_wxbg_key = -1;                                // clima pode ter mudado: refaz o fundo
  s_wx_dirty = true;
}
void display_set_wx_detail(int i, const WxDetail& d) {
  if (i < 0 || i >= 5) return;
  s_wxd[i] = d;
  if (i + 1 > s_wxd_n) s_wxd_n = i + 1;
  s_wx_dirty = true;
}
void display_set_is_day(bool day) { if (s_is_day != day) { s_is_day = day; s_wx_dirty = true; } }
void display_set_agenda(const AgItem* it, int n, int status) {
  if (!s_ag_in) return;
  if (n > AG_MAX) n = AG_MAX;
  if (n < 0) n = 0;
  portENTER_CRITICAL(&s_ag_mux);
  if (it && n) memcpy(s_ag_in, it, sizeof(AgItem) * n);
  s_ag_in_n = n; s_ag_in_st = status; s_ag_new = true;
  portEXIT_CRITICAL(&s_ag_mux);
}
void display_set_agenda_next(const char* quando, const char* tit, int cat) {
  portENTER_CRITICAL(&s_ag_mux);
  snprintf(s_agn_q, sizeof(s_agn_q), "%s", quando ? quando : "");
  snprintf(s_agn_t, sizeof(s_agn_t), "%s", tit ? tit : "");
  s_agn_cat = cat;
  portEXIT_CRITICAL(&s_ag_mux);
}
void display_show_agenda(uint32_t ms) { ag_open(); s_ag_until = millis() + ms; }
bool display_take_agenda_req() { bool r = s_ag_req; s_ag_req = false; return r; }
