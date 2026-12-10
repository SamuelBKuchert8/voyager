# Hardware e peças

## Lista de peças

| Peça | Quantidade | Observação |
|---|---|---|
| ESP32-S3 DevKitC **N16R8** | 1 | 16 MB de flash e 8 MB de PSRAM (octal). A PSRAM é obrigatória: tela, modelo da wake word e áudio da resposta ficam nela |
| ESP32-WROOM-32 DevKit | 1 | Áudio e Bluetooth (A2DP + AVRCP) |
| Microfone INMP441 | 1 | I2S, 3,3 V |
| Amplificador MAX98357A | 1 | I2S classe D, até 3 W |
| Alto-falante 4–8 Ω, 3 W | 1 | |
| Tela TFT 2,8" 240×320 ST7789 com touch (placa TPM408) | 1 | SPI + touch resistivo XPT2046. A ILI9341 2,4" também funciona (`TFT_DRIVER 0`) |
| Battery Shield V8 (2× 18650), saída 5 V / 3 A | 1 | Opcional: para testes, o USB do computador basta |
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

- **5 V** da bateria vão direto (um fio para cada) ao pino **5V** do S3, ao **VIN** do WROOM e ao **VIN** do MAX98357A.
- O **GND é comum** a todas as placas. Sem ele, a UART e o I2S não funcionam.
- Os dois pinos **3V3** do S3 alimentam a tela e o microfone (o LED da tela fica em ponte com o VCC dela).
- O Wi-Fi do S3 puxa picos de corrente. Com cabo ou fonte fracos, a placa reinicia com “QUEDA DE TENSÃO (brownout)”. Por isso a potência do Wi-Fi está limitada a 17 dBm no firmware.

## Tela

- Controlador ST7789, 320×240 em paisagem (`TFT_ROTATION 3`), SPI a **40 MHz**. A 80 MHz, com jumpers, a imagem ficava riscada.
- Touch XPT2046 em um **barramento SPI separado** (SPI3), para não disputar com a tela.
- O pino **T_IRQ** precisa de pull-up. O firmware ativa o pull-up interno; sem ele aparece “toque fantasma”.
- As fontes (Space Grotesk e Inter, em VLW suavizado) e as imagens (textura da Terra, fundos do clima) ficam na flash.
