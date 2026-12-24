//==============================================================
// tcalldash — приём команд для блока «Пульт EML».
// IMAP поверх TLS (обычно imap.mail.ru:993), тот же ящик/логин/пароль,
// что и у SMTP. Команда ищется в теле письма (IMAP SEARCH BODY).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "notify.h"

void em_remote_poll(const notify_cfg_t *c);
bool em_remote_online(void);
bool em_remote_checked(void);
const char *em_remote_error(void);
void em_remote_network_changed(void);
