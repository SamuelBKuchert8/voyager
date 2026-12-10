# Wake word “Voyager”

A palavra de ativação é reconhecida **na própria placa**, sem internet, com o framework **microWakeWord** (Kevin Ahrendt / Open Home Foundation) rodando em TensorFlow Lite Micro no ESP32-S3.

## Treino

| Item | Valor |
|---|---|
| Modelo | MixedNet (microWakeWord) |
| Ambiente | Google Colab, GPU T4 (notebook da comunidade `pafernanr/custom-microwakeword-training-colab`) |
| Amostras positivas | Sintéticas, geradas com Piper TTS em pt_BR (vozes cadu, faber e jeff, qualidade medium) |
| Variantes | “voyager”, “vóiajer”, “voiajer”, “ei vóiajer”, “ei voiajer” |
| Quantidade | 5 variantes × 3 vozes × 250 = 3750 amostras |
| Parâmetros | `CLIP_DURATION_MS 1800`, `TRAINING_STEPS 10000`, `NEGATIVE_CLASS_WEIGHT 20` |
| Saída | `.tflite` quantizado (62 688 bytes), embutido em `include/voyager_model.h` |

## No firmware

- O áudio é processado em janelas de 30 ms, com a média das últimas 3 inferências.
- **Corte:** 0,45 (chamada fraca, de longe) e 0,50 (chamada normal).
- **Confirmação:** o pico nos 240 ms seguintes precisa ser de pelo menos 0,80, ou 0,72 com música tocando. Isso separa a voz do usuário de falas de TV e jogos.
- O ganho do microfone se ajusta sozinho quando a música está alta.
- Com música, um “quase Voyager” abaixa a música por 3 s, para o resto da palavra ser ouvido.
