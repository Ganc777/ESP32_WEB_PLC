//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : tg_remote.h
//--------------------------------------------------------------
// Приём команд Telegram-бота (getUpdates) для блока «Пульт TG».
// Опрос выполняется из notify_task короткими запросами (Wi-Fi).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "notify.h"

/* Один короткий шаг приёма Telegram-команд (getUpdates). Вызывается из
 * notify_task; при s_skip (после старта/смены настроек) только запоминает
 * последний update_id и не выполняет накопившиеся команды. */
void tg_remote_poll(const notify_cfg_t *c);

/* 1 — последний getUpdates прошёл успешно (связь с ботом есть), 0 — нет. */
bool tg_remote_online(void);
/* Был ли уже реальный запрос getUpdates (после него online уже что-то значит). */
bool tg_remote_checked(void);
/* Сбросить результат проверки после смены Wi-Fi <-> PPP. */
void tg_remote_network_changed(void);

/* Нормализация текста команды: нижний регистр (UTF-8 кириллица), обрезка пробелов. */
void tg_text_normalize(const char *src, char *dst, size_t cap);
