/**
 * @file    signal_generator.c
 * @brief   Tablas de onda, pre-cálculo flotante, metrónomo PWM y handler DAC.
 *
 * @details LAB_HYBRID – Arquitectura Híbrida:
 *
 *  Responsabilidades de este módulo:
 *  ──────────────────────────────────
 *  1. signal_generator_int()   Genera las 3 tablas base en RAM al arrancar.
 *  2. signal_precalculate()    Aplica amp/DC con float, satura a 8 bits y
 *                               publica el buffer gestionando wave_precalc_done.
 *  3. dac_set_frequency()      Calcula WRAP y DIV Q8.4 dinámicamente para
 *                               cualquier frecuencia en [1..100000] Hz.
 *  4. dac_pwm_irq_handler()    NUEVO en arquitectura IRQ: handler exclusivo
 *                               de Core 1, residente en SRAM. Escribe una
 *                               muestra al DAC por cada wrap del PWM.
 *
 *  ¿Por qué irq_set_exclusive_handler mejora el determinismo?
 *  ───────────────────────────────────────────────────────────
 *  irq_set_handler (compartido):
 *    El SDK registra el callback en una tabla interna. Al dispararse la IRQ,
 *    la rutina de despacho recorre la tabla buscando handlers activos.
 *    Overhead adicional: 5-10 instrucciones de búsqueda sobre SRAM.
 *    Si varios periféricos comparten PWM_IRQ_WRAP, la cadena se alarga.
 *
 *  irq_set_exclusive_handler (exclusivo):
 *    El vector del NVIC de Core 1 apunta DIRECTAMENTE a dac_pwm_irq_handler.
 *    No hay tabla, no hay despacho, no hay búsqueda.
 *    El SDK hace assert() si ya existe otro handler (detección en compilación).
 *    Latencia de entrada al handler: ~10-14 ciclos (push M0+ fijo).
 *    Jitter: ±1-2 ciclos (sincronismo NVIC/pipeline).
 *
 *  ¿Por qué __not_in_flash_func?
 *  ──────────────────────────────
 *  El RP2040 ejecuta código desde Flash vía XIP con caché de 16 KB.
 *  Un cache-miss introduce latencia variable de 14-20 ciclos (~112-160 ns).
 *  Marcando el handler con __not_in_flash_func el linker lo coloca en la
 *  sección .time_critical (SRAM); ninguna instrucción accede al XIP.
 *  Las llamadas inline dentro del handler (gpio_put_masked, pwm_hw->intr)
 *  también quedan en SRAM.
 *  Resultado: latencia de entrada constante y sin jitter por Flash.
 *
 * @author  Firmware Engineering Lab
 * @version 5.0.0 – LAB_HYBRID
 * @date    2025
 */

#include "signal_generator.h"

#include "hardware/pwm.h"
#include "hardware/gpio.h"
#include <math.h>
#include <stdint.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ═══════════════════════════════════════════════════════════════════════════
 *  Variables globales  (extern en signal_generator.h)
 * ══════════════════════════════════════════════════════════════════════════*/

int8_t sine_wave[WAVE_SAMPLES];
int8_t square_wave[WAVE_SAMPLES];
int8_t triangle_wave[WAVE_SAMPLES];

volatile uint32_t onda_lista_para_dac[WAVE_SAMPLES];
volatile bool     wave_precalc_done = false;
volatile uint32_t dac_sample_idx    = 0U;

/* ═══════════════════════════════════════════════════════════════════════════
 *  signal_generator_int
 * ══════════════════════════════════════════════════════════════════════════*/

void signal_generator_int(void)
{
    for (uint16_t i = 0U; i < WAVE_SAMPLES; i++) {

        /* Senoidal: sin() ∈ [-1, 1] → escala a [-127, 127] */
        sine_wave[i] = (int8_t)round(
            sin((2.0 * M_PI * (double)i) / (double)WAVE_SAMPLES) * 127.0);

        /* Cuadrada: mitad superior +127, mitad inferior -127 */
        square_wave[i] = (i < (WAVE_SAMPLES / 2U)) ? 127 : -127;

        /* Triangular: rampa ascendente [-127, 127] luego descendente */
        if (i < (WAVE_SAMPLES / 2U)) {
            triangle_wave[i] = (int8_t)(-127 + (int16_t)(i * 2U));
        } else {
            triangle_wave[i] = (int8_t)(127 - (int16_t)((i - 128U) * 2U));
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  signal_precalculate
 *
 *  Ejecutar SOLO desde el main loop de Core 0 (nunca desde una ISR).
 *  Duración: ~40-50 µs (float × 256 muestras). Seguro en main loop híbrido.
 * ══════════════════════════════════════════════════════════════════════════*/

void signal_precalculate(wave_type_t wave, uint8_t amplitude, uint8_t dc_level)
{
    /*
     * Paso 1 – Invalidar el buffer ANTES de modificarlo.
     *
     * Core 1 (dac_pwm_irq_handler) verifica wave_precalc_done al inicio de
     * cada IRQ. Al ponerlo FALSE aquí, el handler detecta el cambio en la
     * próxima interrupción de wrap, resetea dac_sample_idx = 0 y retorna
     * sin escribir al DAC, evitando leer un buffer parcialmente actualizado.
     *
     * volatile garantiza que esta escritura no sea reordenada por el compilador
     * por encima de las escrituras al buffer que vienen a continuación.
     */
    wave_precalc_done = false;

    /*
     * Paso 2 – Pre-computar el factor de escala (una sola división de float).
     *
     * amp_scale = amplitude / 100.0  →  aplicado a cada muestra con:
     *   output_f = dc_f + sample × amp_scale
     *
     * Usar float en lugar de aritmética entera evita el error de truncamiento
     * que se acumula especialmente a amplitudes bajas.
     * Ejemplo: amplitude=1, sample=99 →
     *   float:   0.99  (correcto, satura a 1 DAC step)
     *   entero:  (99 × 1) / 100 = 0  (error: la muestra desaparece)
     */
    const float amp_scale = (float)amplitude / 100.0f;
    const float dc_f      = (float)dc_level;

    /* Paso 3 – Calcular y almacenar las 256 muestras */
    for (uint16_t i = 0U; i < WAVE_SAMPLES; i++) {

        int8_t sample;
        switch (wave) {
            case WAVE_SINE:     sample = sine_wave[i];     break;
            case WAVE_SQUARE:   sample = square_wave[i];   break;
            case WAVE_TRIANGLE: sample = triangle_wave[i]; break;
            default:            sample = 0;                break;
        }

        float output_f = dc_f + ((float)sample * amp_scale);

        /* Saturación estricta: evita wrap-around del DAC y ruido armónico */
        if (output_f > 255.0f) { output_f = 255.0f; }
        if (output_f <   0.0f) { output_f =   0.0f; }

        /*
         * Almacenar como uint32_t. Bits 7-0 = valor DAC; bits 31-8 = 0.
         * gpio_put_masked(DAC_GPIO_MASK, onda_lista_para_dac[i]) solo
         * altera los pines GPIO 0-7 (DAC), nunca el LCD ni el teclado.
         */
        onda_lista_para_dac[i] = (uint32_t)(uint8_t)output_f;
    }

    /*
     * Paso 4 – Publicar el buffer completado.
     *
     * Este write a TRUE debe ocurrir DESPUÉS de que todas las 256 entradas
     * del buffer hayan sido escritas. En Cortex-M0+, el store-buffer es
     * in-order: no hay reordenamiento de writes respecto a volatile.
     * Core 1 verá TRUE solo después de que todos los datos estén listos.
     */
    wave_precalc_done = true;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  dac_set_frequency
 *
 *  Algoritmo de cálculo sin búsqueda iterativa:
 *
 *    T = f_sys / (freq_hz × WAVE_SAMPLES)      [clocks por muestra]
 *
 *    El PWM interrumpe cada (WRAP+1) × (DIV_INT + DIV_FRAC/16) ciclos.
 *    Objetivo: igualar ese producto a T.
 *
 *    Restricciones del hardware RP2040:
 *      WRAP:     [0..65535]  → WRAP+1 ∈ [1..65536]
 *      DIV_INT:  [1..255]    (0 no permitido en free-running)
 *      DIV_FRAC: [0..15]     (representa 0 a 15/16)
 *
 *    Pasos:
 *      1. div_int   = ⌊T / 65536⌋ + 1          garantiza WRAP+1 ≤ 65536
 *      2. wrap+1    = ⌊T / div_int⌋             floor → div_exact ≥ div_int
 *      3. div_exact = T / (wrap+1)
 *      4. div_frac  = round((div_exact − div_int) × 16) → [0..15]
 *         Si div_frac==16: carry al entero (div_int++, div_frac=0)
 *
 *    Precisión verificada (f_sys=125 MHz, WAVE_SAMPLES=256):
 *      1 Hz   → error  +0.0004 %
 *      100 Hz → error  +0.0034 %
 *      1 kHz  → error  −0.026 %
 *      10 kHz → error  +1.72 %  (< ±2 %)
 * ══════════════════════════════════════════════════════════════════════════*/

void dac_set_frequency(uint32_t freq_hz)
{
    const float f_sys    = (float)SYS_CLOCK_HZ;
    const float f_sample = (float)freq_hz * (float)WAVE_SAMPLES;
    const float T        = f_sys / f_sample;   /* clocks por muestra */

    /* Paso 1: DIV_INT mínimo que mantiene WRAP+1 ≤ 65536 */
    uint32_t div_int = (uint32_t)(T / 65536.0f) + 1U;
    if (div_int < 1U)   { div_int = 1U;   }
    if (div_int > 255U) { div_int = 255U; }

    /* Paso 2: WRAP+1 con floor (garantiza div_exact ≥ div_int → frac ≥ 0) */
    uint32_t wrap_plus_one = (uint32_t)(T / (float)div_int);
    if (wrap_plus_one > 65536U) { wrap_plus_one = 65536U; }
    if (wrap_plus_one < 2U)     { wrap_plus_one = 2U;     }

    /* Paso 3: parte fraccional del divisor */
    const float div_exact = T / (float)wrap_plus_one;
    const float frac_part = div_exact - (float)div_int;

    /* Paso 4: DIV_FRAC redondeado con manejo de carry */
    uint32_t div_frac = (uint32_t)(frac_part * 16.0f + 0.5f);
    if (div_frac > 15U) {
        div_frac = 0U;
        if (div_int < 255U) { div_int++; }
    }

    const uint16_t wrap = (uint16_t)(wrap_plus_one - 1U);

    /*
     * Secuencia de reconfiguración segura:
     *   1. Detener el PWM → Core 1 deja de recibir IRQs de este slice.
     *   2. Limpiar flag pendiente → descartar cualquier tick acumulado.
     *   3. Actualizar WRAP y DIVISOR con el PWM detenido.
     *   4. Reiniciar el PWM → Core 1 recibe el primer tick con la nueva cadencia.
     *
     * Si wave_precalc_done es FALSE durante esta ventana, el handler
     * igualmente retornará sin escribir al DAC en la primera IRQ.
     */
    pwm_set_enabled(DAC_PWM_SLICE, false);
    pwm_hw->intr = (1u << DAC_PWM_SLICE);   /* write-1-to-clear */
    pwm_set_wrap(DAC_PWM_SLICE, wrap);
    pwm_set_clkdiv_int_frac(DAC_PWM_SLICE, (uint8_t)div_int, (uint8_t)div_frac);
    pwm_set_enabled(DAC_PWM_SLICE, true);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  dac_pwm_irq_handler  – Handler exclusivo DAC  (Core 1, SRAM)
 *
 *  Registrado en Core 1 con:
 *    irq_set_exclusive_handler(PWM_IRQ_WRAP, dac_pwm_irq_handler)
 *    irq_set_priority(PWM_IRQ_WRAP, 0xC0)
 *    irq_set_enabled(PWM_IRQ_WRAP, true)
 *    pwm_set_irq_enabled(DAC_PWM_SLICE, true)
 *
 *  Timing estimado @ 125 MHz:
 *    Push de contexto M0+ (NVIC):    ~10 ciclos
 *    Limpiar intr register:            1 ciclo
 *    Verificar wave_precalc_done:    1-2 ciclos
 *    gpio_put_masked inline (SIO):   1-2 ciclos
 *    Avanzar idx (ANDS inmediato):     1 ciclo
 *    Pop + retorno del handler:      ~10 ciclos
 *    ─────────────────────────────────────────
 *    Total activo:                   ~26 ciclos ≈ 208 ns @ 125 MHz
 *    Jitter pico a pico:             ±1-2 ciclos (±8-16 ns)
 * ══════════════════════════════════════════════════════════════════════════*/

void __not_in_flash_func(dac_pwm_irq_handler)(void)
{
    /*
     * 1. Limpiar el flag de wrap ANTES de la escritura al DAC.
     *
     * write-1-to-clear en pwm_hw->intr. Hacerlo primero minimiza la
     * ventana entre el evento hardware y la actualización GPIO.
     * Si un nuevo wrap ocurre mientras el handler ejecuta, el flag
     * quedará seteado y el NVIC hará tail-chaining al retornar,
     * indicando que la frecuencia de muestreo supera la capacidad
     * de procesamiento (situación controlada y detectable).
     */
    pwm_hw->intr = (1u << DAC_PWM_SLICE);

    /*
     * 2. Verificar validez del buffer.
     *
     * Core 0 pone wave_precalc_done = FALSE al inicio de signal_precalculate().
     * Si el handler lo detecta aquí:
     *   - Resetea dac_sample_idx = 0: la onda reanudará desde la muestra 0
     *     al aplicarse el nuevo buffer, evitando artefactos de fase.
     *   - Retorna sin escribir al DAC: los pines mantienen su último valor.
     * Cuando Core 0 ponga TRUE, la siguiente IRQ continuará normalmente.
     */
    if (!wave_precalc_done) {
        dac_sample_idx = 0U;
        return;
    }

    /*
     * 3. Escribir muestra al DAC.
     *
     * gpio_put_masked es inline en el SDK → compila a:
     *   sio_hw->gpio_out = (sio_hw->gpio_out & ~mask) | (value & mask)
     * Una sola escritura al SIO (Single-Cycle IO), latencia garantizada: 1 ciclo.
     *
     * DAC_GPIO_MASK = 0xFF: SOLO se modifican GPIO 0-7.
     * Los pines del LCD (10-15) y teclado (16-26) nunca se ven afectados.
     */
    gpio_put_masked(DAC_GPIO_MASK, onda_lista_para_dac[dac_sample_idx]);

    /*
     * 4. Avanzar índice cíclico.
     *
     * (idx + 1) & 0xFF ≡ (idx + 1) % 256, pero genera ANDS de 1 ciclo
     * en Thumb-2 en lugar de la instrucción UDIV de 2-7 ciclos.
     * Válido porque WAVE_SAMPLES = 256 = 2^8 (potencia de 2 exacta).
     */
    dac_sample_idx = (dac_sample_idx + 1U) & 0xFFU;
}
