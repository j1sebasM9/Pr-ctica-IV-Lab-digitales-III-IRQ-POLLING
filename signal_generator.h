/**
 * @file    signal_generator.h
 * @brief   Tablas de onda, pre-cálculo flotante, metrónomo PWM e IRQ del DAC.
 *
 * @details LAB_HYBRID – Arquitectura Híbrida (ISR liviana + Polling de banderas):
 *
 *  ┌─────────────────────────────────────────────────────────────────────────┐
 *  │  Rol de este módulo en la arquitectura global                           │
 *  │                                                                         │
 *  │  signal_generator_int()   → tablas base en RAM, una sola vez al boot   │
 *  │  signal_precalculate()    → aplica amp/DC con float, llena el buffer,  │
 *  │                             gestiona wave_precalc_done false → true    │
 *  │  dac_set_frequency()      → calcula WRAP + DIV Q8.4 dinámicamente;    │
 *  │                             detiene PWM, reconfigura, lo reinicia      │
 *  │  dac_pwm_irq_handler()    → handler exclusivo de Core 1 en SRAM.      │
 *  │   [__not_in_flash_func]     Escribe UNA muestra al DAC por cada wrap.  │
 *  └─────────────────────────────────────────────────────────────────────────┘
 *
 * @par Comparativa de las tres arquitecturas del proyecto
 * @code
 *  Característica          │ LAB4 – Polling  │ LAB5 – Full-IRQ │ HÍBRIDO
 *  ────────────────────────┼─────────────────┼─────────────────┼──────────────
 *  Core 1: cadencia DAC    │ tight-loop poll │ __wfi + IRQ     │ __wfi + IRQ
 *  Core 1: jitter DAC      │ ±8 ns           │ ±16 ns          │ ±16 ns
 *  Core 1: consumo CPU     │ 100 %           │ ~1-2 %          │ ~1-2 %
 *  Core 0: teclado         │ super-loop      │ alarma → flags  │ alarma → flags
 *  Core 0: lógica pesada   │ inline en ISR   │ inline en ISR   │ polling en main
 *  Riesgo de saturación    │ bajo            │ ALTO (ISR lenta)│ ninguno
 *  Gestión de eventos      │ ninguno         │ ninguno         │ myFlags_t union
 *  Código DAC en SRAM      │ sí              │ sí              │ sí
 * @endcode
 *
 * @par Sincronización Core 0 (productor) ↔ Core 1 (consumidor IRQ)
 * @code
 *  Core 0                               Core 1  (dac_pwm_irq_handler)
 *  ─────────────────────────────────    ──────────────────────────────────────
 *  wave_precalc_done = false;      →    if (!wave_precalc_done) { idx=0; return; }
 *  [escribe onda_lista_para_dac[]]
 *  wave_precalc_done = true;       →    gpio_put_masked(buf[idx]); idx = (idx+1)&0xFF
 * @endcode
 *
 * @author  Firmware Engineering Lab
 * @version 5.0.0 – LAB_HYBRID
 * @date    2025
 */

#ifndef SIGNAL_GENERATOR_H
#define SIGNAL_GENERATOR_H

#include <stdint.h>
#include <stdbool.h>

/* ═══════════════════════════════════════════════════════════════════════════
 *  Parámetros de la tabla de ondas
 * ══════════════════════════════════════════════════════════════════════════*/

/** @brief Muestras por período completo. Potencia de 2: permite idx & 0xFF en lugar de % 256. */
#define WAVE_SAMPLES    256U

/* ═══════════════════════════════════════════════════════════════════════════
 *  DAC R-2R – 8 bits en GPIO 0-7 (contiguos)
 * ══════════════════════════════════════════════════════════════════════════*/

/**
 * @brief Máscara de GPIOs del DAC (GPIO 0 = LSB … GPIO 7 = MSB).
 *
 * Usada en gpio_put_masked(DAC_GPIO_MASK, val) para garantizar que las
 * escrituras del DAC no afecten los pines del LCD (GPIO 10-15) ni del
 * teclado (GPIO 16-26).
 */
#define DAC_GPIO_MASK   0x000000FFu

/* ═══════════════════════════════════════════════════════════════════════════
 *  Metrónomo PWM – Slice 4 (GPIO 8-9, no conectados, temporizador puro)
 * ══════════════════════════════════════════════════════════════════════════*/

/**
 * @brief Slice PWM usado como generador de tick de cadencia para el DAC.
 *
 * No se habilita salida GPIO en este slice. Solo se usa el flag
 * pwm_hw->intr bit 4 como origen de la IRQ PWM_IRQ_WRAP en Core 1.
 *
 * Slices sin conflicto:
 *   0-3 → GPIO 0-7   (DAC, sin salida PWM activa)
 *   5   → GPIO 10-11 (LCD RS/E)
 *   6   → GPIO 12-13 (LCD D4-D5)
 *   7   → GPIO 14-15 (LCD D6-D7)
 *   → Slice 4 (GPIO 8-9) libre como temporizador puro.
 */
#define DAC_PWM_SLICE   4U

/** @brief Frecuencia del sistema. Ajustar si se usa set_sys_clock_*(). */
#define SYS_CLOCK_HZ    125000000UL

/* ═══════════════════════════════════════════════════════════════════════════
 *  Tipo de onda
 * ══════════════════════════════════════════════════════════════════════════*/

typedef enum {
    WAVE_SINE     = 0,  /**< Senoidal.   */
    WAVE_SQUARE   = 1,  /**< Cuadrada.   */
    WAVE_TRIANGLE = 2   /**< Triangular. */
} wave_type_t;

/* ═══════════════════════════════════════════════════════════════════════════
 *  Tablas de onda base  (rango ±127, int8_t, generadas en RAM al inicio)
 * ══════════════════════════════════════════════════════════════════════════*/

extern int8_t sine_wave[WAVE_SAMPLES];
extern int8_t square_wave[WAVE_SAMPLES];
extern int8_t triangle_wave[WAVE_SAMPLES];

/* ═══════════════════════════════════════════════════════════════════════════
 *  Buffer pre-calculado y banderas de sincronización
 * ══════════════════════════════════════════════════════════════════════════*/

/**
 * @brief Buffer pre-calculado 256 × uint32_t.
 *
 * Bits 7-0: valor DAC [0..255]. Bits 31-8: siempre 0.
 * Se pasa directamente a: gpio_put_masked(DAC_GPIO_MASK, onda_lista_para_dac[i])
 */
extern volatile uint32_t onda_lista_para_dac[WAVE_SAMPLES];

/**
 * @brief Bandera de sincronización productor (Core 0) / consumidor (Core 1).
 *
 * FALSE → buffer en construcción; el handler no escribe al DAC y resetea idx.
 * TRUE  → buffer válido; el handler consume muestras normalmente.
 */
extern volatile bool wave_precalc_done;

/**
 * @brief Índice de muestra actual dentro del buffer (propiedad de Core 1).
 *
 * Reseteado a 0 cuando wave_precalc_done == false, garantizando que la onda
 * reanude siempre desde la muestra 0 al aplicar nuevos parámetros.
 */
extern volatile uint32_t dac_sample_idx;

/* ═══════════════════════════════════════════════════════════════════════════
 *  API pública
 * ══════════════════════════════════════════════════════════════════════════*/

/**
 * @brief  Genera tablas base senoidal, cuadrada y triangular en RAM.
 * @note   Usa libm (sin, round). Llamar UNA SOLA VEZ desde Core 0 al inicio.
 */
void signal_generator_int(void);

/**
 * @brief  Pre-calcula onda_lista_para_dac[] con amplitud, DC y saturación.
 *
 * @details Por cada muestra:
 *   output_f = (float)dc_level + (float)sample × (amplitude / 100.0f)
 *   Saturación estricta a [0.0, 255.0] antes de convertir a uint8_t.
 *   Gestiona wave_precalc_done internamente: false → [256 writes] → true.
 *
 * @param[in] wave       Tipo de onda.
 * @param[in] amplitude  Amplitud [0..100] %.
 * @param[in] dc_level   Nivel DC [0..255] (128 = punto medio del DAC).
 * @note  Ejecutar SOLO desde Core 0 (en el main loop, no en una ISR).
 */
void signal_precalculate(wave_type_t wave, uint8_t amplitude, uint8_t dc_level);

/**
 * @brief  Configura el PWM metrónomo para la frecuencia de salida deseada.
 *
 * @details Algoritmo de cálculo dinámico WRAP + divisor Q8.4:
 *
 *   T = f_sys / (freq_hz × WAVE_SAMPLES)    [clocks por muestra]
 *
 *   1. div_int   = ⌊T / 65536⌋ + 1          → garantiza WRAP ≤ 65535
 *   2. wrap+1    = ⌊T / div_int⌋             → floor: div_exact ≥ div_int
 *   3. div_exact = T / (wrap+1)
 *   4. div_frac  = round((div_exact − div_int) × 16) → [0..15]
 *
 *   Esta fórmula evita el desbordamiento del divisor de 8 bits a bajas
 *   frecuencias (< 100 Hz) donde T > 65536 × 255 ciclos.
 *
 *   La función detiene el PWM, limpia el flag pendiente, aplica los nuevos
 *   WRAP/DIV y lo reinicia. Core 1 recibirá la primera IRQ con la nueva
 *   cadencia tras el primer wrap con los parámetros actualizados.
 *
 * @param[in] freq_hz  Frecuencia de salida en Hz [1..100000].
 * @note  Ejecutar SOLO desde Core 0, después de que Core 1 esté listo.
 */
void dac_set_frequency(uint32_t freq_hz);

/**
 * @brief  Handler exclusivo de interrupción PWM – cadencia DAC (Core 1, SRAM).
 *
 * @details Registrado con irq_set_exclusive_handler(PWM_IRQ_WRAP, ...) en Core 1.
 *          Atributo __not_in_flash_func → el linker lo coloca en .time_critical
 *          (SRAM), eliminando el jitter por cache-miss XIP (±14-20 ciclos).
 *
 *          Secuencia por cada wrap del PWM:
 *            1. pwm_hw->intr = (1u << DAC_PWM_SLICE)  → limpiar flag.
 *            2. if (!wave_precalc_done) → dac_sample_idx = 0; return.
 *            3. gpio_put_masked(DAC_GPIO_MASK, onda_lista_para_dac[dac_sample_idx]).
 *            4. dac_sample_idx = (dac_sample_idx + 1) & 0xFF.
 *
 * @note  Invocada exclusivamente por el vector de interrupción del NVIC de Core 1.
 *        No llamar desde código de usuario.
 */
void dac_pwm_irq_handler(void);

#endif /* SIGNAL_GENERATOR_H */
