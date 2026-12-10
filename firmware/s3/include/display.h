#pragma once
// Tela do Voyager (ST7789 2,8" touch ou ILI9341 2,4", 320x240, SPI) — desenhada numa tarefa própria (núcleo 0, prioridade baixa),
// para nunca atrapalhar o microfone nem o streaming de áudio.
#include <stdint.h>
#include <stddef.h>

enum UiState : uint8_t {
  UI_IDLE = 0,     // repouso: núcleo + sonda em órbita, hora, data e clima
  UI_LISTEN,       // ouvindo: sonar reagindo à voz
  UI_THINK,        // pensando: entre o fim da fala e a resposta
  UI_SPEAK,        // falando: ondas reagindo ao áudio da resposta
};

bool display_init();                                  // liga a tela e cria a tarefa de desenho
void display_set_state(UiState s);
void display_set_level(float level);                  // 0..1: volume do microfone ou da fala
void display_set_weather(int temp, const char* desc); // clima mostrado no repouso
void display_set_city(const char* city);
// Música do celular (Bluetooth no WROOM): no repouso, se estiver tocando, mostra a tela Música
void display_set_music(const char* title, const char* artist, const char* album,
                       bool playing, uint32_t dur_ms, uint32_t pos_ms, bool connected);
void display_set_cover(const uint8_t* jpg, size_t len);   // capa do álbum (JPEG 200x200); len=0 = sem capa
// Tela Clima (Open-Meteo): previsão de hoje + próximos 4 dias, mostrada quando perguntam do tempo
struct WxDay { char dia[12]; int max, min, pop, code; };
// Detalhe de um dia (tela aberta ao tocar no cartão): 0 = hoje, 1-4 = os cartões
struct WxDetail { char dia[16], data[24], desc[32]; int code, tmax, tmin, pop, wind; char nasce[6], poe[6]; int8_t t[24]; };
void display_set_forecast(int code, int tmax, int tmin, int pop, const WxDay* days, int n);
void display_show_weather(uint32_t ms);
// Próximas horas da tela Clima (estilo app do celular). kind: 0 hora normal, 1 pôr do sol, 2 nascer do sol.
struct WxHour { char lb[8]; int8_t t, pop; int16_t code; uint8_t kind, night; };
void display_set_wx_hours(const WxHour* h, int n, int feels, const char* resumo);
// Toque na tela Música: 'P' anterior, 'T' tocar/pausar, 'N' próxima, 0 = nada (o loop manda ao WROOM)
char display_take_touch_cmd();
// Telas de Wi-Fi (toque no ícone): o main faz a busca e a conexão.
bool display_wifi_open();                             // true = tela de Wi-Fi aberta (wake word pausada)
// 'S' = buscar redes, 'C' = conectar em ssid/pass (pass "\x01" = usar a senha salva); 0 = nada
char display_take_wifi_req(char* ssid, size_t ssz, char* pass, size_t psz);
void display_set_wifi_list(const char (*ssids)[33], const int8_t* rssi, const bool* lock, const bool* saved, int n, const char* cur);
void display_set_wifi_status(int st, const char* msg);   // 0 conectando, 1 conectou, 2 falhou
// Tela Configurações (engrenagem): volumes 0-100, tema 0-2 (Nebulosa, Claro, Grafite), cidade do clima.
// Pedidos novos em display_take_wifi_req: 'V' volumes mudaram, 'T' tema mudou, 'G' trocar cidade (nome no ssid), 'R' reiniciar.
void display_set_settings(int voz, int musica, int tema, const char* cidade);
void display_get_settings(int* voz, int* musica, int* tema);
void display_set_about(const char* ver, const char* ip, const char* ssid, int rssi);
// Microfone (ícone do canto): desligado = a Voyager não escuta a wake word.
bool display_mic_muted();
void display_set_mic_muted(bool m);
void display_set_wx_detail(int i, const WxDetail& d);
void display_set_is_day(bool day);                    // à noite a tela Clima mostra a lua
// Agenda (Google Agenda pela ponte): cards por categoria (0 outros, 1 estudo, 2 esporte, 3 saúde, 4 reunião, 5 festa),
// rolagem com o dedo até o fim do mês, e o próximo compromisso na tela inicial (tocar abre a Agenda).
struct AgItem { char dia[16]; char sub[48]; char tit[48]; uint8_t cat, hoje; };
void display_set_agenda(const AgItem* it, int n, int status);   // status: 0 carregando, 1 ok, 2 erro, 3 script antigo
void display_set_agenda_next(const char* quando, const char* tit, int cat);   // tit "" = nada marcado
void display_show_agenda(uint32_t ms);
bool display_take_agenda_req();                     // true = a tela Agenda abriu e quer dados novos
