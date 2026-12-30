# Hardware e peças

## Lista de peças

| Peça | Quantidade | Observação |
|---|---|---|
| ESP32-S3 DevKitC **N16R8** | 1 | 16 MB de flash e 8 MB de PSRAM (octal). A PSRAM é obrigatória: tela, modelo da wake word e áudio da resposta ficam nela |
| ESP32-WROOM-32 DevKit | 1 | Áudio e Bluetooth (A2DP + AVRCP) |
| Microfone INMP441 | 1 | I2S, 3,3 V |
| Amplificador MAX98357A | 1 | I2S classe D, até 3 W |
| Alto-falante 4–8 Ω, 3 W | 1 | |
| Tela TFT 2,4" 240×320 ST7789 com touch e slot SD | 1 | SPI + touch resistivo XPT2046 |
| Pilhas Samsung INR18650-35E (3500 mAh) | 2 | Umas 7 h longe da tomada. Opcional: para testes, o USB do computador basta |
| Suporte 2× 18650 **em paralelo** | 1 | Tem que dar 3,0 a 4,2 V nos fios; em série (7,4 V) não serve |
| Placa de carga e boost USB-C 5 V / 2 A | 1 | Carrega as pilhas pelo USB-C e entrega 5 V às placas, inclusive enquanto carrega |
| Botão de pressão 12 mm sem trava (momentâneo) | 1 | No ponto K da placa de carga: um toque liga, dois desligam |
| Capacitor eletrolítico 1000 µF 10 V | 1 | No VIN e GND do MAX98357A: segura os picos do som na bateria |
| Jumpers fêmea-fêmea | — | Ligação direta pino a pino, sem protoboard. Fios curtos na tela; na versão final, solde ou use conectores |
| Caixa | 1 | Protótipo em papelão; versão final em madeira, com frente inclinada (modelada no Fusion) |

## Por que duas placas

| ESP32-S3 (“cérebro”) | ESP32-WROOM (“som”) |
|---|---|
| Wi-Fi, TLS, Gemini Live, wake word, tela, touch e microfone | Bluetooth Clássico (A2DP), que o ESP32-S3 **não tem** |
| PSRAM de 8 MB para os buffers grandes | Toca a voz (streaming) e a música no mesmo I2S |
| | Mistura sem atraso: a voz tem prioridade e a música é descartada enquanto ela fala |

O ESP32-S3 só tem Bluetooth LE, que não transmite música de celular. Por isso o WROOM-32 é usado como “caixa de som” Bluetooth e também como saída de voz. As duas placas se falam por UART a 921600 baud.

## Alimentação

- Duas 18650 num suporte em paralelo vão no **B+** e **B−** da placa de carga e boost (USB-C, 5 V / 2 A). Ela carrega como celular e alimenta a Voyager ao mesmo tempo.
- Do **5V+** da placa saem dois fios soldados: um no pino **5V** do S3 e outro no **VIN** do WROOM. Do **5V−** saem dois fios para os GND. O MAX98357A continua pegando 5 V e GND do WROOM.
- O botão traseiro (12 mm, sem trava) vai no **K** e no **5V−**: um toque liga, dois toques rápidos desligam. Nenhum código cuida disso: é a própria placa de carga.
- Um capacitor de **1000 µF 10 V** fica soldado no VIN e GND do MAX98357A (faixa no GND). Na batida forte do som, ele entrega a energia na hora e a tensão não cai.
- A placa de carga desliga sozinha abaixo de 50 mA: não coloque as duas placas em deep sleep ao mesmo tempo.
- O **GND é comum** a todas as placas. Sem ele, a UART e o I2S não funcionam.
- Os dois pinos **3V3** do S3 alimentam a tela e o microfone (o LED da tela fica em ponte com o VCC dela).
- O Wi-Fi do S3 puxa picos de corrente. Com cabo ou fonte fracos, a placa reinicia com “QUEDA DE TENSÃO (brownout)”. Por isso a potência do Wi-Fi está limitada a 17 dBm no firmware. Na bateria, use fios de 22 AWG curtos e soldados.

## Tela

- Controlador ST7789, 320×240 em paisagem (`TFT_ROTATION 3`), SPI a **40 MHz**. A 80 MHz, com jumpers, a imagem ficava riscada.
- Touch XPT2046 em um **barramento SPI separado** (SPI3), para não disputar com a tela.
- O pino **T_IRQ** precisa de pull-up. O firmware ativa o pull-up interno; sem ele aparece “toque fantasma”.
- As fontes (Space Grotesk e Inter, em VLW suavizado) e as imagens (textura da Terra, fundos do clima) ficam na flash.
