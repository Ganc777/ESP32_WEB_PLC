#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Печатает в лог версию IDF, модель и ревизию чипа, размер flash, PSRAM и heap.
 * Вызывать один раз в начале app_main(): это первое, что нужно видеть в логе. */
void shared_print_env(void);

#ifdef __cplusplus
}
#endif
