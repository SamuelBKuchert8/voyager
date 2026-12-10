# Software

## Fluxo de uma conversa

1. **Escuta local:** o S3 lê o INMP441 a 16 kHz e roda o modelo **microWakeWord** (TensorFlow Lite Micro) a cada 30 ms. Para aceitar a palavra, a probabilidade precisa passar de 0,45 e confirmar um **pico ≥ 0,80** nos 240 ms seguintes (0,72 com música tocando). O log mostra `RECUSADA` quando o disparo é falso.
2. **Bipe e gravação:** o S3 manda `BEEP` ao WROOM. Ao mesmo tempo, uma tarefa no núcleo 0 já abre o WebSocket do **Gemini Live** e envia a configuração.
3. **Voz em tempo real:** enquanto você fala, o áudio (PCM 16 kHz, filtrado e normalizado) vai em pedaços de 0,5 s. O fim da fala é detectado por silêncio de **0,65 s** (1,3 s no começo da frase).
4. **Resposta:** o Live devolve áudio a 24 kHz em base64. O S3 decodifica na PSRAM e envia ao WROOM em **streaming**, que começa a tocar depois de 0,2 s de áudio.
5. **Ferramentas (function calling):**
   - `pesquisar_internet`: abre uma segunda sessão Live com Pesquisa Google;
   - `controlar_musica`: pausar, tocar, próxima ou anterior pelo AVRCP;
   - `agenda_*`, `tarefa_*`, `email_*` e `contato_buscar`: usam a ponte Apps Script.
6. **Conversa:** se a resposta termina com uma pergunta, o microfone abre de novo **sem wake word e sem bipe** (até 3 trocas seguidas).

Hora, data, clima de agora, previsão de 7 dias e a música atual vão no contexto. Assim, essas perguntas são respondidas na hora, sem pesquisa.

## Tarefas do FreeRTOS (ESP32-S3)

| Tarefa | Núcleo | Função |
|---|---|---|
| `loopTask` | 1 | Wake word, gravação, conversa |
| `tela` | 0 | Desenha a tela (sprite 320×240 na PSRAM); 20 quadros/s em repouso, 30 com animação |
| `clima` | 0 | Clima a cada 15 min, capa do álbum, duração da música, agenda da tela |
| `live_pre` | 0 | Abre a conexão com o Gemini enquanto você fala |
| `voz_envio` | 0 | Envia a fala ao Gemini durante a gravação |
| `live_srch` | 0 | Sessão com Pesquisa Google |
| `memoria` | 0 | Relatório de RAM (só quando está baixa) |

## Protocolo S3 ↔ WROOM (UART 921600 8N1)

**S3 → WROOM**, comandos em texto terminados em `\n`:

| Comando | Efeito |
|---|---|
| `BEEP` / `ERR` | Bipe de confirmação / de erro |
| `AUDIO:<bytes>:<rate>` | Seguido de PCM 16 bits mono |
| `STREAM:<rate>` | Seguido de blocos `[len 16 bits LE][PCM]`; `len=0` encerra |
| `MPAUSE` `MPLAY` `MNEXT` `MPREV` | Controle da música do celular (AVRCP) |
| `MHOLD` / `MRESUME` | Pausa só se estiver tocando / volta só se o MHOLD pausou |
| `MDUCK` | Abaixa a música por 3 s (talvez alguém disse “Voyager”) |
| `VOL <voz> <música>` | Volumes em % (0–200), definidos na tela Configurações |

**WROOM → S3**, um byte de controle de fluxo:

- `A`: 1024 bytes consumidos;
- `D`: concluído;
- `E`: erro.

Em repouso, o WROOM também manda a linha `#<hex>` com título, artista, álbum, estado, duração e posição da música. O hex é escrito em minúsculas, então nunca contém `A`, `D` ou `E` e não confunde o controle de fluxo.

## Clima

- **Open-Meteo:** atual, horário e 16 dias. Se o modelo prevê chuva com 0 mm, a tela mostra o tempo pelas nuvens.
- **METAR:** usa a estação mais próxima até 45 km, com altitude parecida (diferença de até 250 m) e medição de menos de 90 min. Ela dá a chuva e a trovoada **medidas** e a temperatura. Com CAVOK ou sem sensor de nuvens, a cobertura de nuvens vem da previsão.

## Tela

Feita com a LovyanGFX. As telas são:

- **Repouso:** planeta Terra girando, com nuvens, luzes das cidades e céu do dia, entardecer e noite. Chuva e tempestade têm intensidade pelo tipo.
- **Ouvindo e pensando:** sonar.
- **Falando:** ondas que acompanham o volume da voz.
- **Clima:** próximas horas, próximos dias e detalhe do dia.
- **Música:** capa de 240×240, controles e barra de progresso.
- **Agenda:** cards por categoria.
- **Wi-Fi:** lista de redes e teclado.
- **Configurações e Diagnóstico.**

Para tirar uma demonstração das transições do clima, toque na hora na tela inicial.

## Bibliotecas

| Placa | Bibliotecas |
|---|---|
| S3 | Arduino-ESP32 2.0.17 (`espressif32@6.9.0`), ArduinoJson 7, LovyanGFX 1.1.16, TensorFlow Lite Micro (Arduino_TensorFlowLite_ESP32) |
| WROOM | Arduino-ESP32, ESP32-A2DP (pschatzmann) |
