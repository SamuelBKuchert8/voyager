# Problemas comuns

| Sintoma | Causa | Solução |
|---|---|---|
| A placa reinicia sozinha, com “QUEDA DE TENSÃO” no log | Fonte ou cabo USB fraco | Use uma fonte de 5 V / 2 A ou mais. O Wi-Fi já está limitado a 17 dBm |
| O Upload deu SUCCESS, mas o log mostra a versão antiga | O Monitor abriu depois do boot ou prendeu a porta | Feche o Monitor, grave, abra de novo e aperte RST. Confira a versão na 1ª linha |
| `PSRAM não encontrada` | Configuração da placa | `board_build.arduino.memory_type = qio_opi` e `-D BOARD_HAS_PSRAM` no `platformio.ini` |
| Toque fantasma na tela | T_IRQ solto | Confira o fio no GPIO6. O firmware liga o pull-up |
| Cores em negativo | Inversão da ST7789 | Troque `TFT_INVERT` em `display.cpp` |
| Imagem com riscos | SPI rápido demais para jumpers | Use 40 MHz (padrão) ou 26,67 MHz, com fios curtos |
| A voz não toca | UART invertida ou sem GND comum | Troque TX/RX. Ao ligar, o S3 manda um bipe: se ele não tocar, é a ligação |
| Wake word dispara com TV ou jogo | Pico de confirmação baixo | Aumente `WAKE_CONFIRM_MIN` em `main.cpp`. O log mostra `RECUSADA` com o pico |
| Não acorda de longe | Pico real abaixo de 0,80 | Diminua `WAKE_CONFIRM_MIN` com cuidado (por exemplo, 0,75) |
| Clima diferente da janela | Modelo de previsão | O log `[S3] Clima agora:` mostra se veio do aeroporto (METAR) ou da previsão |
| A barra da música não anda no PC | O Windows não manda a posição pelo AVRCP | É normal: com o PC, a barra fica parada e só a duração aparece |
| Agenda diz `chave inválida` | `TOKEN` diferente | Confira a propriedade `TOKEN` do script e a URL em `agenda_secret.h` |
