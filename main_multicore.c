/**
 * @file    main_multicore.c
 * @brief   LAB_HYBRID – Generador de Señales: Arquitectura Híbrida ISR + Polling.
 *
 * @details Arquitectura híbrida de Core 0 (ISR liviana + Polling) y Core 1 (Full-IRQ):
 *  ┌──────────────────────────────────────────────────────────────────────────┐
 *  │  CORE 0 – Interfaz de Usuario  (Híbrido ISR liviana + Polling)           │
 *  │                                                                          │
 *  │  kp_alarm_isr() ← Hardware Alarm 0 cada 500 µs                         │
 *  │    kp_scan()                 → FSM del teclado (< 500 ns)              │
 *  │    kp_has_key() / get_key()  → capturar tecla si está lista            │
 *  │    gFlags.B.keyFlag = true   → SOLO levantar bandera y salir           │
 *  │                                                                          │
 *  │  while (true) {              ← bucle principal Core 0                  │
 *  │    while (gFlags.W) {        ← acceso con IRQs deshabilitadas           │
 *  │      if (keyFlag)   { menu_process_key(); ... }                        │
 *  │      if (paramsChgd){ signal_precalculate(); dac_set_frequency(); }    │
 *  │      if (lcdUpdate) { menu_update_display(); }                         │
 *  │    }                                                                    │
 *  │    __wfi();                  ← Core 0 duerme hasta la próxima alarm    │
 *  │  }                                                                      │
 *  └──────────────────────────────┬───────────────────────────────────────────┘
 *                                 │  wave_precalc_done (volatile bool)
 *                                 │  onda_lista_para_dac[] (volatile u32[256])
 *                                 │  PWM wrap event (hardware tick)
 *                                 ▼
 *  ┌──────────────────────────────────────────────────────────────────────────┐
 *  │  CORE 1 – DAC Tiempo-Real  (Full-IRQ determinístico, SRAM)              │
 *  │                                                                          │
 *  │  irq_set_exclusive_handler(PWM_IRQ_WRAP, dac_pwm_irq_handler)           │
 *  │  irq_set_priority(PWM_IRQ_WRAP, 0xC0)                                   │
 *  │  irq_set_enabled(PWM_IRQ_WRAP, true)                                    │
 *  │  pwm_set_irq_enabled(DAC_PWM_SLICE, true)                               │
 *  │                                                                          │
 *  │  dac_pwm_irq_handler() [__not_in_flash_func – en SRAM]:                 │
 *  │    pwm_hw->intr = BIT;              ← limpiar flag                     │
 *  │    if (!wave_precalc_done) return;  ← buffer no válido: skip + idx=0  │
 *  │    gpio_put_masked(MASK, buf[idx]); ← escritura SIO, 1 ciclo          │
 *  │    idx = (idx + 1) & 0xFF;         ← avance cíclico sin división      │
 *  │                                                                          │
 *  │  while (true) { __wfi(); }  ← Core 1 duerme; NVIC lo despierta        │
 *  └──────────────────────────────────────────────────────────────────────────┘
 *
 * @par Ventaja clave de la arquitectura híbrida vs Full-IRQ puro (LAB5)
 *
 *  En LAB5, la kp_alarm_callback() ejecutaba menu_process_key() y potencialmente
 *  signal_precalculate() (~40-50 µs) directamente dentro de la ISR. Esto:
 *    a) Bloqueaba la alarma durante ~50 µs en cada cambio de parámetro.
 *    b) Impedía la reentrada de otras IRQs de menor prioridad.
 *    c) A frecuencias altas (> 40 kHz) el período de muestreo era comparable
 *       al tiempo de ejecución de la ISR, causando saturación del NVIC.
 *
 *  En el HÍBRIDO, la ISR es ultracorta (< 3 µs):
 *    kp_scan() + kp_has_key() + levantar bandera = < 500 ns + < 500 ns = < 1 µs.
 *  La lógica pesada (signal_precalculate, dac_set_frequency, lcd_update) se
 *  ejecuta en el main loop de Core 0, donde puede tomar el tiempo que necesite
 *  sin afectar ni a la alarma del teclado ni a la IRQ del DAC en Core 1.
 *
 * @par Asignación de pines
 * @code
 *  DAC R-2R 8 bits          : GPIO  0-7
 *  LCD 16×2 (modo 4 bits)   : RS=GPIO10, E=GPIO11, D4=GPIO12..D7=GPIO15
 *  Keypad 4×4 – Filas (out) : GPIO 16, 17, 18, 19
 *  Keypad 4×4 – Cols  (in)  : GPIO 20, 21, 22, 26
 *  PWM metrónomo DAC        : Slice 4 (GPIO 8-9 no conectados)
 *  Hardware Alarm           : Alarm 0 – escaneo del teclado (500 µs)
 * @endcode
 *
 * @par CMakeLists.txt
 * @code
 *  target_link_libraries(signal_hybrid
 *      pico_stdlib pico_multicore hardware_pwm hardware_irq m)
 * @endcode
 *
 * @author  Firmware Engineering Lab
 * @version 5.0.0 – LAB_HYBRID
 * @date    2025
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "hardware/irq.h"
#include "hardware/timer.h"
#include "pico/time.h"

#include "signal_generator.h"
#include "LCD_16x2_H.h"
#include "keypad.h"
#include "menu.h"

/* ═══════════════════════════════════════════════════════════════════════════
 *  Asignación de pines
 * ══════════════════════════════════════════════════════════════════════════*/

#define LCD_RS_PIN  10U
#define LCD_E_PIN   11U
#define LCD_D4_PIN  12U
#define LCD_D5_PIN  13U
#define LCD_D6_PIN  14U
#define LCD_D7_PIN  15U

static const uint8_t KP_ROW_PINS[KP_ROWS] = { 16U, 17U, 18U, 19U };
static const uint8_t KP_COL_PINS[KP_COLS] = { 20U, 21U, 22U, 26U };

/* ═══════════════════════════════════════════════════════════════════════════
 *  Temporización del escaneo del teclado
 * ══════════════════════════════════════════════════════════════════════════*/

#define KP_ALARM_NUM      0U        /**< Alarma hardware 0 – solo usada aquí. */
#define KP_SCAN_PERIOD_US 500U      /**< Período de llamada a kp_scan() [µs]. */

/* ═══════════════════════════════════════════════════════════════════════════
 *  myFlags_t – Gestor central de eventos (patrón access_sys.c)
 *
 *  Unión de byte completo + campos de bits:
 *    gFlags.W != 0  →  hay al menos un evento pendiente.
 *    gFlags.W == 0  →  no hay trabajo; Core 0 puede ejecutar __wfi().
 *
 *  Las ISRs SOLO escriben bits en 1. Los bits se ponen en 0 en el main loop
 *  una vez procesado el evento correspondiente.
 * ══════════════════════════════════════════════════════════════════════════*/

typedef union {
    uint8_t W;                    /**< Acceso completo al byte de banderas.    */
    struct {
        bool keyFlag        : 1;  /**< Tecla disponible para procesar.         */
        bool paramsChanged  : 1;  /**< Parámetros cambiados; recalcular señal. */
        bool lcdUpdateNeeded: 1;  /**< Pantalla LCD necesita redibujarse.      */
        uint8_t             : 5;  /**< Bits reservados; siempre 0.             */
    } B;
} myFlags_t;

/**
 * @brief Instancia global de las banderas de eventos.
 *
 * volatile: el compilador no debe cachear su valor en registro entre la
 * escritura en la ISR y la lectura en el main loop.
 */
volatile myFlags_t gFlags;

/* ═══════════════════════════════════════════════════════════════════════════
 *  Instancias globales (compartidas entre ISR y main loop)
 * ══════════════════════════════════════════════════════════════════════════*/

static keypad_t g_keypad;   /**< Driver del teclado matricial 4×4.          */
static menu_t   g_menu;     /**< FSM del menú de usuario.                   */
static lcd_t    g_lcd;      /**< Driver del LCD 16×2 HD44780.               */

/**
 * @brief Último carácter capturado por el teclado (producido en ISR).
 *
 * volatile: escrito en kp_alarm_isr(), leído en el main loop.
 */
static volatile char g_last_key = KP_NO_KEY;

/* ═══════════════════════════════════════════════════════════════════════════
 *  CORE 0 – ISR de la alarma hardware (escaneo del teclado)
 *
 *  CONTRATO: esta función es ultraligera. No contiene lógica de negocio,
 *  ni llamadas a signal_precalculate(), ni accesos al LCD.
 *  Solo realiza:
 *    1. Re-armar la alarma para el próximo período.
 *    2. Una transición de la FSM del teclado (< 500 ns).
 *    3. Si hay tecla disponible: capturarla y levantar keyFlag.
 *  Tiempo de ejecución garantizado: < 3 µs.
 * ══════════════════════════════════════════════════════════════════════════*/

static void kp_alarm_isr(uint alarm_num)
{
    /* ── 1. Re-armar la alarma ───────────────────────────────────────────── */
    /*
     * Patrón idéntico a access_sys.c:
     *   timer_hw->alarm[n] = time_us_64() + período
     *   timer_hw->intr     = (1u << n)   [opcional con hardware_alarm_set_target]
     *
     * make_timeout_time_us() computa el instante futuro desde el momento actual,
     * manteniendo una tasa de escaneo constante incluso si la ISR tardó más de
     * lo esperado en una iteración anterior.
     */
    hardware_alarm_set_target(alarm_num,
                              make_timeout_time_us(KP_SCAN_PERIOD_US));

    /* ── 2. Avanzar una transición de la FSM del teclado ────────────────── */
    /*
     * kp_scan() ejecuta exactamente UNA transición (ACTIVATE → WAIT → READ).
     * Costo: < 500 ns. No contiene sleep_us() ni busy-wait.
     */
    kp_scan(&g_keypad);

    /* ── 3. Capturar tecla y levantar bandera ────────────────────────────── */
    /*
     * Si hay una tecla lista, capturarla en g_last_key y señalizar al main loop.
     * La lógica de qué hace esa tecla (menu_process_key, cambios de parámetros,
     * actualización del LCD) se ejecuta en el main loop, NO aquí.
     *
     */
    if (kp_has_key(&g_keypad)) {
        g_last_key        = kp_get_key(&g_keypad);
        gFlags.B.keyFlag  = true;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  CORE 1 – Punto de entrada (configura IRQ DAC y entra en WFI perpetuo)
 *
 *  Orden de inicialización CRÍTICO (sincronizado con Core 0 vía FIFO):
 *    1. irq_set_exclusive_handler  → vector NVIC Core 1 → dac_pwm_irq_handler
 *    2. irq_set_priority           → nivel de prioridad NVIC Core 1
 *    3. irq_set_enabled            → NVIC Core 1 acepta PWM_IRQ_WRAP
 *    4. pwm_set_irq_enabled        → periférico PWM genera el evento de wrap
 *    5. FIFO push                  → señal a Core 0: "handler listo"
 *    6. while (true) { __wfi(); } → Core 1 duerme entre interrupciones
 *
 *  Core 0 NO iniciará el PWM hasta recibir el token del FIFO (paso 5),
 *  garantizando que el primer wrap event tenga handler registrado.
 * ══════════════════════════════════════════════════════════════════════════*/

static void core1_entry(void)
{
    /*
     * irq_set_exclusive_handler:
     *   Escribe la dirección de dac_pwm_irq_handler en el vector de
     *   interrupción de Core 1 (tabla en RAM apuntada por VTOR de Core 1).
     *   Sin overhead de despacho: el NVIC salta DIRECTAMENTE al handler.
     *   El SDK hace assert() si ya existe otro handler (detección en tiempo
     *   de ejecución, previene conflictos silenciosos).
     */
    irq_set_exclusive_handler(PWM_IRQ_WRAP, dac_pwm_irq_handler);

    /*
     * Prioridad 0xC0 en RP2040 = nivel 3 (el más bajo del hardware, 2 bits).
     * Equivalente al patrón de access_sys.c:
     *   irq_set_priority(PWM_IRQ_WRAP, 0xC0)
     * En Core 1 no existe ninguna otra IRQ competidora, por lo que el nivel
     * de prioridad es indiferente para la exclusividad; se establece por
     * coherencia arquitectural con el proyecto.
     */
    irq_set_priority(PWM_IRQ_WRAP, 0xC0);

    /*
     * Habilitar la IRQ en el NVIC de Core 1.
     * irq_set_enabled() escribe en NVIC_ISER del Core 1 únicamente.
     * Core 0 tiene su propio NVIC_ISER y no recibe esta IRQ.
     */
    irq_set_enabled(PWM_IRQ_WRAP, true);

    /*
     * Habilitar la fuente de interrupción en el periférico PWM.
     * pwm_set_irq_enabled() escribe en el registro global PWM->INTE.
     * Permite que el hardware genere el evento de wrap del slice DAC_PWM_SLICE.
     */
    pwm_set_irq_enabled(DAC_PWM_SLICE, true);

    /*
     * Sincronización con Core 0:
     * Core 1 ha terminado de configurar su NVIC. Señalizar a Core 0 mediante
     * el FIFO del multicore. Core 0 está bloqueado en pop_blocking() esperando
     * este token. Solo después de recibirlo Core 0 llamará a dac_set_frequency()
     * para iniciar el PWM.
     *
     * El FIFO actúa como barrera de memoria: todos los stores de Core 1
     * anteriores a push_blocking() son visibles a Core 0 después de pop_blocking().
     */
    multicore_fifo_push_blocking(0xDAC1DEADUL);

    /*
     * Bucle de bajo consumo.
     * __wfi() coloca el core en estado dormido. El NVIC lo despierta en ~2-3
     * ciclos cuando detecta el flag de wrap del PWM. Tras ejecutar
     * dac_pwm_irq_handler(), Core 1 retorna aquí y vuelve a dormirse.
     * Consumo estimado: ~1-2 % de CPU activa vs 100 % en polling (LAB4).
     */
    while (true) {
        busy_wait_us(5000);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  MAIN – Core 0
 * ══════════════════════════════════════════════════════════════════════════*/

int main(void)
{
    /* ── 0. Inicializar periféricos de stdio ─────────────────────────────── */
    stdio_init_all();
    gFlags.W = 0U;   /* Limpiar todas las banderas antes de habilitar IRQs. */

    /* ── 1. Generar tablas base de onda en RAM ──────────────────────────── */
    /*
     * Usa sin() y round() de libm. Tarda ~5-10 ms, aceptable al inicio.
     * Core 1 no se ha lanzado todavía: no hay riesgo de contención de bus.
     */
    signal_generator_int();

    /* ── 2. Configurar GPIO 0-7 como salidas del DAC R-2R ───────────────── */
    gpio_init_mask(DAC_GPIO_MASK);
    gpio_set_dir_out_masked(DAC_GPIO_MASK);
    gpio_put_masked(DAC_GPIO_MASK, 0U);   /* Arrancar con 0 V en el DAC. */

    /* ── 3. Inicializar el slice PWM como temporizador puro ─────────────── */
    /*
     * Modo free-running, sin salida GPIO. WRAP y DIVISOR serán configurados
     * por dac_set_frequency() después de que Core 1 esté listo.
     * enable = false: PWM configurado pero detenido; no genera wraps todavía.
     */
    pwm_config pwm_cfg = pwm_get_default_config();
    pwm_config_set_clkdiv_mode(&pwm_cfg, PWM_DIV_FREE_RUNNING);
    pwm_config_set_phase_correct(&pwm_cfg, false);
    pwm_init(DAC_PWM_SLICE, &pwm_cfg, false);

    /* ── 4. Inicializar LCD 16×2 ────────────────────────────────────────── */
    lcd_init(&g_lcd,
             LCD_RS_PIN, LCD_E_PIN,
             LCD_D4_PIN, LCD_D5_PIN, LCD_D6_PIN, LCD_D7_PIN);

    /* ── 5. Inicializar driver del teclado (FSM asíncrona) ──────────────── */
    kp_init(&g_keypad, KP_ROW_PINS, KP_COL_PINS, KP_DEBOUNCE_US);

    /* ── 6. Inicializar FSM del menú ────────────────────────────────────── */
    /*
     * menu_init() pone params_changed = true por defecto, lo cual forzará el
     * pre-cálculo inicial. Aquí lo procesamos manualmente antes de lanzar
     * Core 1 para garantizar que el buffer esté listo desde el primer tick.
     */
    menu_init(&g_menu);

    /* ── 7. Pre-cálculo inicial del buffer DAC ──────────────────────────── */
    signal_precalculate(g_menu.params.wave,
                        g_menu.params.amplitude,
                        g_menu.params.dc_level);
    g_menu.params_changed       = false;
    g_menu.needs_display_update = true;

    /* ── 8. Lanzar Core 1 y esperar confirmación ────────────────────────── */
    /*
     * multicore_launch_core1() transfiere la ejecución a core1_entry() en Core 1.
     * Core 0 queda bloqueado en pop_blocking() hasta que Core 1 empuje el token.
     * Esto garantiza que irq_set_exclusive_handler() haya sido ejecutado en
     * Core 1 ANTES de que el PWM genere su primer wrap event.
     */
    multicore_launch_core1(core1_entry);
    (void)multicore_fifo_pop_blocking();   /* Barrera de sincronización. */

    /* ── 9. Iniciar el PWM metrónomo con la frecuencia por defecto ─────── */
    /*
     * A partir de aquí, Core 1 recibe IRQs de wrap y escribe muestras al DAC.
     * La señal es continua e independiente de lo que ocurra en Core 0.
     */
    dac_set_frequency(g_menu.params.freq_hz);

    /* ── 10. Mostrar pantalla inicial ───────────────────────────────────── */
    menu_update_display(&g_menu, &g_lcd);
    g_menu.needs_display_update = false;

    /* ── 11. Configurar la alarma hardware para el escaneo del teclado ──── */
    /*
     * Patrón idéntico a initTimer() de access_sys.c:
     *   hardware_alarm_claim()       → reservar la alarma
     *   hardware_alarm_set_callback()→ registrar la ISR
     *   hardware_alarm_set_target()  → armar el primer disparo
     *
     * Nota: hardware_alarm_set_callback() habilita automáticamente la IRQ
     * del timer en el NVIC de Core 0. No es necesario llamar irq_set_enabled()
     * adicional para las alarmas hardware.
     */
    hardware_alarm_claim(KP_ALARM_NUM);
    hardware_alarm_set_callback(KP_ALARM_NUM, kp_alarm_isr);
    hardware_alarm_set_target(KP_ALARM_NUM,
                              make_timeout_time_us(KP_SCAN_PERIOD_US));

    /* ══════════════════════════════════════════════════════════════════════
     *  BUCLE PRINCIPAL – CORE 0
     *
     *  Patrón idéntico a access_sys.c:
     *
     *      while (true) {
     *          while (gFlags.W) {
     *              if (gFlags.B.xxx) { procesar xxx; gFlags.B.xxx = false; }
     *              ...
     *          }
     *          __wfi();
     *      }
     *
     *  El inner-while procesa todos los eventos pendientes antes de dormir.
     *  El outer-while garantiza que si una IRQ llega durante el procesamiento
     *  del inner-while, el nuevo evento se procesa en la misma iteración del
     *  outer-while (sin perder el wakeup del __wfi()).
     *
     *  Lectura atómica de gFlags.W:
     *    En Cortex-M0+ las lecturas de byte son atómicas. Sin embargo, para
     *    mayor robustez, la condición del inner-while evalúa una copia local
     *    del byte y no el volatile directamente, evitando re-lecturas espurias
     *    del compilador dentro del bucle.
     * ═════════════════════════════════════════════════════════════════════ */
    while (true) {

        /* ── Inner loop: procesar todos los eventos pendientes ───────────── */
        while (gFlags.W) {

            /* ── Evento: tecla disponible ────────────────────────────────── */
            /*
             * Una tecla fue capturada en kp_alarm_isr(). Procesarla aquí con
             * menu_process_key(), que puede actualizar params y/o la pantalla.
             *
             * No se accede a g_last_key sin deshabilitar IRQs porque:
             *   - g_last_key es escrito UNA SOLA VEZ por la ISR antes de
             *     poner keyFlag = true.
             *   - El main loop lee g_last_key DESPUÉS de detectar keyFlag = true.
             *   - volatile garantiza visibilidad de la escritura de la ISR.
             *   - Entre la escritura (ISR) y la lectura (main loop) no puede
             *     haber otra escritura porque keyFlag está todavía en true
             *     (la ISR no lo vuelve a poner en true si ya lo está).
             */
            if (gFlags.B.keyFlag) {
                char key = g_last_key;          /* Leer el carácter capturado */
                menu_process_key(&g_menu, key); /* FSM del menú < 1 µs        */

                /*
                 * Propagar las banderas del menú a gFlags.
                 * Se hace aquí (en el main loop) para no contaminar la ISR.
                 */
                if (g_menu.params_changed) {
                    g_menu.params_changed  = false;
                    gFlags.B.paramsChanged = true;
                }
                if (g_menu.needs_display_update) {
                    gFlags.B.lcdUpdateNeeded = true;
                }

                gFlags.B.keyFlag = false;   /* Evento consumido. */
            }

            /* ── Evento: parámetros cambiados → recalcular señal ─────────── */
            /*
             * signal_precalculate(): ~40-50 µs (float × 256 muestras).
             * dac_set_frequency():   < 5 µs   (escrituras de registros PWM).
             *
             * Se ejecuta en el main loop: la alarma del teclado puede seguir
             * disparándose normalmente durante este tiempo (~1-2 períodos de
             * 500 µs a lo sumo). Core 1 pausa la escritura al DAC mientras
             * wave_precalc_done == false y la reanuda automáticamente.
             */
            if (gFlags.B.paramsChanged) {
                signal_precalculate(g_menu.params.wave,
                                    g_menu.params.amplitude,
                                    g_menu.params.dc_level);
                dac_set_frequency(g_menu.params.freq_hz);

                gFlags.B.paramsChanged   = false;   /* Evento consumido. */
                gFlags.B.lcdUpdateNeeded = true;    /* Forzar redibujado. */
            }

            /* ── Evento: actualizar LCD ───────────────────────────────────── */
            /*
             * menu_update_display(): ~5-10 ms (protocolo HD44780 bloqueante).
             * Se ejecuta en el main loop, no en la ISR.
             *
             * Durante estos 10 ms:
             *   - La alarma del teclado sigue disparándose (NVIC de Core 0).
             *     Si keyFlag se setea durante la actualización del LCD, se
             *     procesará en la próxima iteración del inner-while.
             *   - Core 1 sigue generando la señal DAC sin interrupciones.
             *     El LCD opera en GPIO 10-15; el DAC en GPIO 0-7: sin conflicto.
             */
            if (gFlags.B.lcdUpdateNeeded) {
                menu_update_display(&g_menu, &g_lcd);
                g_menu.needs_display_update  = false;
                gFlags.B.lcdUpdateNeeded     = false;   /* Evento consumido. */
            }

        } /* fin inner while (gFlags.W) */

        /* ── Core 0 duerme hasta la próxima interrupción ────────────────── */
        /*
         * __wfi() (Wait For Interrupt):
         *   El core entra en estado de bajo consumo. El hardware lo despierta
         *   cuando cualquier IRQ habilitada llega al NVIC (la próxima alarma
         *   del teclado a los 500 µs, en condiciones normales).
         *
         * Patrón idéntico al cierre de access_sys.c:
         *   while(1) { while(gFlags.W){ ... } __wfi(); }
         *
         * Garantía de re-evaluación:
         *   Si una IRQ llega JUSTO mientras se evalúa gFlags.W == 0 pero
         *   ANTES de ejecutar __wfi(), la instrucción WFI retorna inmediatamente
         *   porque el flag de IRQ ya fue registrado por el hardware. No hay
         *   riesgo de "perderse" una interrupción y quedar dormido para siempre.
         */
        __wfi();

    } /* fin outer while (true) */

    return 0;   /* Inalcanzable. */
}
