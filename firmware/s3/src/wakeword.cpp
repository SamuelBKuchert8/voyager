// =====================================================================
//  Wake word local (microWakeWord) para o ESP32-S3
//
//  Áudio 16 kHz -> microfrontend (janela 30 ms, passo 10 ms, 40 canais,
//  redução de ruído + PCAN + log) -> int8 -> modelo de streaming TFLite
//  (a cada 3 quadros = 30 ms) -> probabilidade -> média deslizante.
//  Parâmetros iguais aos usados no treino (pymicro-features / ESPHome).
// =====================================================================
#include "wakeword.h"
#include <esp_heap_caps.h>

#include <TensorFlowLite_ESP32.h>
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/micro_error_reporter.h"
#include "tensorflow/lite/schema/schema_generated.h"
extern "C" {
#include "tensorflow/lite/experimental/microfrontend/lib/frontend.h"
#include "tensorflow/lite/experimental/microfrontend/lib/frontend_util.h"
}

#include "voyager_model.h"   // gerado a partir do voyager.tflite (g_wake_model / g_wake_model_len)

#define WW_FEATURES        40
#define WW_ARENA_BYTES     (32 * 1024)   // o modelo usa ~22 KB (log "arena usada"); 48 KB desperdiçava 26 KB de RAM interna
#define WW_IGNORE_FIRST    50            // inferências ignoradas após reset (~1,5 s)
#define WW_MAX_WINDOW      16

static tflite::MicroErrorReporter s_err;
static tflite::MicroMutableOpResolver<20> s_ops;
static tflite::MicroInterpreter* s_interp = nullptr;
static uint8_t* s_arena = nullptr;
static FrontendConfig s_fcfg;
static FrontendState s_fstate;
static bool s_ready = false;

static int s_stride = 3;                  // quadros por inferência (lido do modelo)
static int s_frame = 0;                   // quadros já colocados na entrada
static uint8_t s_probs[WW_MAX_WINDOW];
static int s_window = 5, s_pidx = 0, s_ignore = WW_IGNORE_FIRST;
static int s_cutoff = 217;                // 0,85 * 255
static float s_peak = 0;
static uint8_t s_hist[16]; static int s_hidx = 0;   // probabilidade crua das últimas 16 inferências (diagnóstico)

static void fill_frontend_config(FrontendConfig* c) {
  FrontendFillConfigWithDefaults(c);
  c->window.size_ms = 30;
  c->window.step_size_ms = 10;
  c->filterbank.num_channels = WW_FEATURES;
  c->filterbank.lower_band_limit = 125.0f;
  c->filterbank.upper_band_limit = 7500.0f;
  c->noise_reduction.smoothing_bits = 10;
  c->noise_reduction.even_smoothing = 0.025f;
  c->noise_reduction.odd_smoothing = 0.06f;
  c->noise_reduction.min_signal_remaining = 0.05f;
  c->pcan_gain_control.enable_pcan = 1;
  c->pcan_gain_control.strength = 0.95f;
  c->pcan_gain_control.offset = 80.0f;
  c->pcan_gain_control.gain_bits = 21;
  c->log_scale.enable_log = 1;
  c->log_scale.scale_shift = 6;
}

bool wake_init(float probability_cutoff, int sliding_window) {
  s_cutoff = (int)(probability_cutoff * 255.0f + 0.5f);
  s_window = constrain(sliding_window, 1, WW_MAX_WINDOW);

  fill_frontend_config(&s_fcfg);
  if (!FrontendPopulateState(&s_fcfg, &s_fstate, 16000)) {
    Serial.println("[WAKE] Falha ao iniciar o extrator de características.");
    return false;
  }

  const tflite::Model* model = tflite::GetModel(g_wake_model);
  s_ops.AddCallOnce();     s_ops.AddVarHandle();      s_ops.AddReshape();
  s_ops.AddReadVariable(); s_ops.AddStridedSlice();   s_ops.AddConcatenation();
  s_ops.AddAssignVariable(); s_ops.AddConv2D();       s_ops.AddMul();
  s_ops.AddAdd();          s_ops.AddMean();           s_ops.AddFullyConnected();
  s_ops.AddLogistic();     s_ops.AddQuantize();       s_ops.AddDepthwiseConv2D();
  s_ops.AddAveragePool2D(); s_ops.AddMaxPool2D();     s_ops.AddPad();
  s_ops.AddPack();         s_ops.AddSplitV();

  s_arena = (uint8_t*)heap_caps_malloc(WW_ARENA_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!s_arena) s_arena = (uint8_t*)ps_malloc(WW_ARENA_BYTES);
  if (!s_arena) { Serial.println("[WAKE] Sem memória para o modelo."); return false; }

  tflite::MicroAllocator* ma = tflite::MicroAllocator::Create(s_arena, WW_ARENA_BYTES, &s_err);
  tflite::MicroResourceVariables* mrv = tflite::MicroResourceVariables::Create(ma, 20);
  static tflite::MicroInterpreter interp(model, s_ops, ma, &s_err, mrv);
  s_interp = &interp;
  if (s_interp->AllocateTensors() != kTfLiteOk) {
    Serial.println("[WAKE] AllocateTensors falhou (modelo incompatível ou arena pequena).");
    return false;
  }
  TfLiteTensor* in = s_interp->input(0);
  if (in->type != kTfLiteInt8 || in->dims->size < 3 || in->dims->data[2] != WW_FEATURES) {
    Serial.println("[WAKE] Formato de entrada inesperado no modelo.");
    return false;
  }
  s_stride = in->dims->data[1];
  Serial.printf("[WAKE] Modelo local pronto: %u bytes, arena usada %u bytes, passo %d, corte %.2f, janela %d\n",
                (unsigned)g_wake_model_len, (unsigned)s_interp->arena_used_bytes(), s_stride,
                probability_cutoff, s_window);
  s_ready = true;
  wake_reset();
  return true;
}

void wake_reset() {
  s_frame = 0;
  s_pidx = 0;
  s_ignore = WW_IGNORE_FIRST;
  s_peak = 0;
  memset(s_probs, 0, sizeof(s_probs));
  memset(s_hist, 0, sizeof(s_hist)); s_hidx = 0;
}

void wake_history(char* out, size_t n) {             // "3 5 12 40 77 81 ..." (x100), da mais antiga à mais nova
  size_t o = 0; out[0] = 0;
  for (int k = 0; k < 16 && o + 5 < n; k++) o += snprintf(out + o, n - o, "%d ", (s_hist[(s_hidx + k) & 15] * 100 + 127) / 255);
}
float wake_peak() { float p = s_peak; s_peak = 0; return p; }   // lê e zera (pico dos últimos 10 s)

// Coloca um quadro de 40 características na entrada; roda o modelo a cada s_stride quadros.
static bool push_features(const uint16_t* v, float* prob_out) {
  int8_t* in = s_interp->input(0)->data.int8 + s_frame * WW_FEATURES;
  for (int i = 0; i < WW_FEATURES; i++) {
    int32_t q = (((int32_t)v[i] * 256) + 333) / 666 - 128;   // mesma conversão do ESPHome
    in[i] = (int8_t)constrain(q, -128, 127);
  }
  if (++s_frame < s_stride) return false;
  s_frame = 0;

  if (s_interp->Invoke() != kTfLiteOk) return false;
  uint8_t p = s_interp->output(0)->data.uint8[0];
  s_probs[s_pidx] = p;
  s_hist[s_hidx] = p; s_hidx = (s_hidx + 1) & 15;
  s_pidx = (s_pidx + 1) % s_window;

  int sum = 0;
  for (int i = 0; i < s_window; i++) sum += s_probs[i];
  float avg = (float)sum / (float)s_window;
  if (prob_out) *prob_out = avg / 255.0f;
  if (s_ignore > 0) { s_ignore--; return false; }
  if (avg / 255.0f > s_peak) s_peak = avg / 255.0f;
  return avg > s_cutoff;
}

bool wake_process(const int16_t* samples, size_t n, float* prob_out) {
  if (!s_ready) return false;
  bool hit = false;
  while (n > 0) {
    size_t used = 0;
    FrontendOutput out = FrontendProcessSamples(&s_fstate, samples, n, &used);
    if (used == 0) break;
    samples += used;
    n -= used;
    if (out.size == WW_FEATURES && push_features(out.values, prob_out)) hit = true;
  }
  return hit;
}
