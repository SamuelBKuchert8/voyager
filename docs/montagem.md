# Montagem e pinagem

> Versão interativa, com mapa e checklist de cada fio: [`site/index.html`](../site/index.html).

Sem protoboard: cada fio vai **direto de um pino ao outro** (jumper fêmea-fêmea). Faça as ligações **com tudo desligado** e confira o GND comum antes de ligar a energia.

## Etapa 1 — Energia

O Battery Shield tem mais de um pino de 5 V e de GND: use um par para cada placa e um para o amplificador (etapa 4). Se o seu tiver só um par, emende os fios.

| De | Para | Observação |
|---|---|---|
| Bateria 5V (1) | S3 **5V** | |
| Bateria GND (1) | S3 **G** | |
| Bateria 5V (2) | WROOM **VIN** | |
| Bateria GND (2) | WROOM **GND** | GND comum entre as placas |

## Etapa 2 — Ligação entre as placas (UART, 921600 baud)

| ESP32-S3 | ESP32-WROOM | Observação |
|---|---|---|
| GPIO17 (TX) | GPIO16 (RX2) | cruzado: TX → RX |
| GPIO18 (RX) | GPIO17 (TX2) | cruzado: RX ← TX |

## Etapa 3 — Microfone INMP441 (no S3)

| INMP441 | ESP32-S3 |
|---|---|
| VDD | 3V3 (o 2º pino 3V3; nunca 5 V) |
| GND | G (lado do GPIO21) |
| L/R | G (outro G do mesmo lado = canal esquerdo) |
| WS | GPIO10 |
| SCK | GPIO11 |
| SD | GPIO12 |

## Etapa 4 — Amplificador MAX98357A (no WROOM)

| MAX98357A | ESP32-WROOM |
|---|---|
| VIN | Bateria 5V (3) |
| GND | Bateria GND (3) |
| BCLK | GPIO26 |
| LRC | GPIO25 |
| DIN | GPIO22 |
| SD, GAIN | soltos (liga, ganho de 9 dB) |
| + / − | alto-falante |

## Etapa 5 — Tela 2,4" ST7789 (SPI2 do S3)

| Tela | ESP32-S3 |
|---|---|
| VCC | 3V3 do **ESP32-WROOM** (no 3V3 do S3 a tela não ligou nos testes; o GND é comum) |
| GND | G (lado do GPIO21) |
| CS | GPIO15 |
| RESET | GPIO4 |
| DC | GPIO16 |
| SDI (MOSI) | GPIO13 |
| SCK | GPIO14 |
| LED | ponte para o VCC na própria tela |
| SDO (MISO) | GPIO21 |

## Etapa 6 — Touch XPT2046 (SPI3 próprio)

| Touch | ESP32-S3 |
|---|---|
| T_CLK | GPIO7 |
| T_CS | GPIO5 |
| T_DIN | GPIO8 |
| T_DO | GPIO9 |
| T_IRQ | GPIO6 (com pull-up, ativado no firmware) |

A calibração fica em `firmware/s3/src/display.cpp` (`TOUCH_RAW_LEFT/RIGHT/TOP/BOTTOM`).

## Etapa 7 — Gravar o firmware

1. Abra `firmware/wroom` no PlatformIO, conecte o WROOM e clique em **Upload**.
2. Abra `firmware/s3`, conecte o S3 e clique em **Upload**. Feche o Monitor antes, porque ele prende a porta COM.
3. No Monitor, a primeira linha mostra `Iniciando assistente Voyager v_xxxx`, e logo depois aparece `Pronto em … ms. Diga "voyager".`
4. No celular, pareie o Bluetooth **Voyager** para tocar música.

Se o S3 não entrar em modo de gravação: segure **BOOT**, aperte **RST**, solte **BOOT** e grave de novo.
