# Montagem e pinagem

> Versão interativa, com mapa e checklist de cada fio: [`site/index.html`](../site/index.html).

Sem protoboard: cada fio vai **direto de um pino ao outro** (jumper fêmea-fêmea). Faça as ligações **com tudo desligado** e confira o GND comum antes de ligar a energia.

## Etapa 1 — Energia

Duas pilhas 18650 num suporte **em paralelo** (fio vermelho no **B+**, preto no **B−**) alimentam a placa de carga e boost USB-C 5 V / 2 A. Dos pontos **5V+** e **5V−** saem dois fios soldados cada, um para cada placa (fio 22 AWG, curto). O amplificador pega 5 V e GND do WROOM (etapa 4). O botão traseiro de 12 mm sem trava vai no **K** e no **5V−**: um toque liga, dois desligam.

> **Cores dos fios:** a coluna "Cor do fio" é a cor dos jumpers do protótipo original, para conferir fio por fio. Você pode usar outras cores; o que vale é o pino.

| De | Para | Observação |
|---|---|---|
| Suporte (+) | Placa de carga **B+** | Medir antes: 3,0 a 4,2 V, nunca 7 ou 8 V |
| Suporte (−) | Placa de carga **B−** | |
| Placa de carga 5V+ (1) | S3 **5V** | |
| Placa de carga 5V− (1) | S3 **G** | |
| Placa de carga 5V+ (2) | WROOM **VIN** | |
| Placa de carga 5V− (2) | WROOM **GND** | GND comum entre as placas |
| Botão traseiro (1) | Placa de carga **K** | Tanto faz qual terminal |
| Botão traseiro (2) | Placa de carga **5V−** | |

## Etapa 2 — Ligação entre as placas (UART, 921600 baud)

| ESP32-S3 | ESP32-WROOM | Cor do fio | Observação |
|---|---|---|---|
| GPIO17 (TX) | GPIO16 (RX2) | laranja | cruzado: TX → RX |
| GPIO18 (RX) | GPIO17 (TX2) | amarelo | cruzado: RX ← TX |
| GND (G do fim do J3) | GND (fileira do GPIO22) | preto | GND comum entre as placas |

## Etapa 3 — Microfone INMP441 (no S3)

| INMP441 | ESP32-S3 | Cor do fio |
|---|---|---|
| VDD | 3V3 (o 2º pino 3V3; nunca 5 V) | vermelho |
| GND | G (lado do GPIO21) | preto |
| L/R | G (outro G do mesmo lado = canal esquerdo) | branco |
| WS | GPIO10 | verde |
| SCK | GPIO11 | marrom |
| SD | GPIO12 | roxo |

## Etapa 4 — Amplificador MAX98357A (no WROOM)

| MAX98357A | ESP32-WROOM | Cor do fio |
|---|---|---|
| VIN | VIN | vermelho |
| GND | GND | preto |
| BCLK | GPIO26 | verde |
| LRC | GPIO25 | azul |
| DIN | GPIO22 | roxo |
| SD, GAIN | soltos (liga, ganho de 9 dB) |
| + / − | alto-falante |

**Capacitor 1000 µF 10 V:** solde por baixo do MAX98357A, no **VIN** (perna comprida) e no **GND** (lado da faixa), sem tirar os fios. Ele segura os picos do som para nada reiniciar na bateria.

## Etapa 5 — Tela 2,4" ST7789 (SPI2 do S3)

| Tela | ESP32-S3 | Cor do fio |
|---|---|---|
| VCC | 3V3 do **ESP32-WROOM** (no 3V3 do S3 a tela não ligou nos testes; o GND é comum) | vermelho |
| GND | G do S3 (fim do J1) | laranja |
| CS | GPIO15 | amarelo |
| RESET | GPIO4 | verde |
| DC | GPIO16 | azul |
| SDI (MOSI) | GPIO13 | roxo |
| SCK | GPIO14 | cinza |
| LED | 3V3 do S3 (o 1º pino 3V3) | amarelo |
| SDO (MISO) | GPIO21 | laranja |

## Etapa 6 — Touch XPT2046 (SPI3 próprio)

| Touch | ESP32-S3 | Cor do fio |
|---|---|---|
| T_CLK | GPIO7 | branco |
| T_CS | GPIO5 | cinza |
| T_DIN | GPIO8 | roxo |
| T_DO | GPIO9 | azul |
| T_IRQ | GPIO6 (com pull-up, ativado no firmware) | verde |

A calibração fica em `firmware/s3/src/display.cpp` (`TOUCH_RAW_LEFT/RIGHT/TOP/BOTTOM`).

## Etapa 7 — Gravar o firmware

1. Abra `firmware/wroom` no PlatformIO, conecte o WROOM e clique em **Upload**.
2. Abra `firmware/s3`, conecte o S3 e clique em **Upload**. Feche o Monitor antes, porque ele prende a porta COM.
3. No Monitor, a primeira linha mostra `Iniciando assistente Voyager v_xxxx`, e logo depois aparece `Pronto em … ms. Diga "voyager".`
4. No celular, pareie o Bluetooth **Voyager** para tocar música.

Se o S3 não entrar em modo de gravação: segure **BOOT**, aperte **RST**, solte **BOOT** e grave de novo.
