// =====================================================================
//  Wake word local (microWakeWord + TensorFlow Lite Micro) - "Voyager"
//  Roda no próprio ESP32-S3: nenhum áudio sai da placa até a detecção.
// =====================================================================
#pragma once
#include <Arduino.h>

// Inicializa o extrator de características e o modelo. Retorna false se falhar
// (aí o firmware volta a usar a detecção pelo Groq).
bool wake_init(float probability_cutoff, int sliding_window);

// Limpa o estado (chamar depois de uma detecção ou depois que a voz tocou).
void wake_reset();

// Entrega áudio PCM 16 bits / 16 kHz. Retorna true quando a wake word é detectada.
// prob_out recebe a média recente da probabilidade (0 a 1), útil para o log.
bool wake_process(const int16_t* samples, size_t n, float* prob_out);

// Maior probabilidade vista desde o último wake_reset() (diagnóstico).
float wake_peak();

// Probabilidade crua das últimas 16 inferências (x100, 30 ms cada), da mais antiga à mais nova (diagnóstico).
void wake_history(char* out, size_t n);
