//==============================================================
// tcalldash — приём команд для блока «Пульт EML».
// IMAP поверх TLS (обычно imap.mail.ru:993), тот же ящик/логин/пароль,
// что и у SMTP. Команда — точное совпадение декодированной темы (SUBJECT).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "notify.h"

void em_remote_poll(const notify_cfg_t *c);
bool em_remote_online(void);
bool em_remote_checked(void);
const char *em_remote_error(void);
void em_remote_network_changed(void);

/* Диагностика для /api/status: только числовые счётчики UID, без почты и адресов. */
typedef struct {
    uint32_t uidvalidity;
    uint32_t last_uid;
    uint32_t uidnext;
    uint32_t polls;
    uint32_t ok_polls;
    uint32_t new_uids;
    uint32_t last_new;
    bool     skip;
} em_remote_diag_t;
void em_remote_get_diag(em_remote_diag_t *out);
