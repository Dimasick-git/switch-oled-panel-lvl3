/*
 * Copyright (c) 2026 RCUkey
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _PANEL_DUMP_H_
#define _PANEL_DUMP_H_

#include <utils/types.h>
#include <memory_map.h>

/*
 * Снятие карты вендорских регистров панели Samsung AMS699VC01 (OLED).
 *
 * ---------------------------------------------------------------------------
 * ГЛАВНОЕ: КОГДА панель вообще отвечает.
 * ---------------------------------------------------------------------------
 * Панель разговаривает с нами только пока DSI сконфигурирован как host: в
 * DSI_CONTROL стоит HOST_ENABLE, а в DSI_HOST_CONTROL - TX_TRIG_HOST. Такое
 * окно в жизни консоли ровно одно, и оно внутри display_init(): между подъёмом
 * панели и переключением DSI в видеорежим (_di_dsi_host_mode_config). Именно
 * там hekate читает идентификатор панели и делает свой собственный E2-замок, и
 * именно там это работает.
 *
 * Как только display_init() досчитал до конца, DSI_HOST_CONTROL становится
 * TX_TRIG_SOL, а DSI_CONTROL - VIDEO_ENABLE вместо HOST_ENABLE. Наш host-пакет
 * после этого ждёт start-of-line, которого от контроллера ещё/уже нет так, как
 * нам надо, и до панели не доходит. Это та же стена, из-за которой снять дамп
 * не вышло ни из меню, ни из Nyx, ни из сисмодуля под HOS: там DSI везде уже в
 * видеорежиме. Прогон на железе из меню дал ровно это - 0 ответивших регистров
 * из 176 и <READ FAILED> на замке.
 *
 * Поэтому дамп снимается ОДИН раз, изнутри display_init(), и никогда больше.
 *
 * ---------------------------------------------------------------------------
 * Как это разложено по коду.
 * ---------------------------------------------------------------------------
 *   panel_dump_request()  - зовётся из bootloader/main.c ДО display_init(),
 *                           передаёт "снимать / не снимать" (гейт по VOL+).
 *                           Ни одного пакета в панель не отправляет.
 *   (внутри di.c)         - display_init() в нужной точке сам вызывает съём.
 *   panel_dump_get()      - оболочки берут готовый отчёт и кладут его на карту.
 *
 * Оболочек две - текстовое меню hekate (bootloader/frontend/fe_tools.c) и
 * графическая Nyx (отдельный бинарь, nyx/nyx_gui/frontend/gui_info.c). Обе
 * только читают буфер: в панель они больше не лезут вообще.
 *
 * В панель за весь дамп пишется РОВНО две команды: снятие замка 0xE2 и его
 * возврат. Между ними в коде нет ни одного return, поэтому замок возвращается
 * на любом исходе, включая полностью провалившийся обход.
 */

// Имя файла отчёта в корне карты. Одно на обе оболочки, чтобы не разъехалось.
#define PANEL_DUMP_FILENAME "panel_dump.txt"

// Магия валидности буфера. DRAM после холодного старта - мусор, и без явной
// метки оболочка не отличит "дамп не снимали" от случайного совпадения байт.
#define PANEL_DUMP_MAGIC 0x504D5544 // 'DUMP'

// Состояние буфера. Всё, кроме DONE, означает "текста нет, есть только причина".
enum
{
	PANEL_DUMP_ST_INVALID  = 0, // Загрузчик до буфера вообще не дошёл.
	PANEL_DUMP_ST_SKIPPED  = 1, // VOL+ не держали: в панель не ушло ни байта.
	PANEL_DUMP_ST_NOPANEL  = 2, // Панель не AMS699VC01: тоже ни байта.
	PANEL_DUMP_ST_NOMEM    = 3, // Не хватило кучи под таблицу ответов.
	PANEL_DUMP_ST_DONE     = 4  // Дамп снят, текст в txt.
};

typedef struct _panel_dump_res_t
{
	u16  panel_id;       // Декодированный ID панели (для сообщения об ошибке).
	u32  panel_id_raw;   // Он же в сыром виде.

	bool lock_before_ok; // Замок 0xE2 прочитался ДО снятия.
	bool lock_after_ok;  // ...ПОСЛЕ снятия.
	bool lock_final_ok;  // ...ПОСЛЕ возврата.

	bool lvl3_before;    // Третий уровень был открыт ещё до нас (заводом/HOS).
	bool lvl2_open;      // Второй уровень открылся после снятия.
	bool lvl3_open;      // Третий уровень открылся после снятия - главный итог.
	bool relock_ok;      // Возврат замка подтверждён перечитыванием.

	bool have_stub;      // Нашлась дежурная отписка (см. PD_STUB_MIN_HITS).
	u8   stub_val;       // Её байт.
	u32  stub_hits;      // Сколько раз встретилась.

	u32  real_cnt;       // Регистров, ответивших НЕ отпиской.
	u32  reg_cnt;        // Сколько регистров обошли всего (может быть меньше
	                     // полного диапазона, если сработал бюджет времени).
	u32  reg_total;      // Сколько регистров в диапазоне вообще.
	u32  us_spent;       // Сколько микросекунд занял весь дамп.
	u32  txt_len;        // Сколько байт отчёта реально записано в буфер.
} panel_dump_res_t;

/*
 * Общий буфер hekate <-> Nyx, лежит по PANEL_DUMP_ADDR (см. memory_map.h).
 * Заполняется загрузчиком, читается обеими оболочками. Размер txt считается от
 * PANEL_DUMP_SZ, чтобы структура гарантированно влезала в отведённое окно.
 */
typedef struct _panel_dump_box_t
{
	u32 magic;
	u32 state;               // PANEL_DUMP_ST_*
	panel_dump_res_t res;
	char txt[PANEL_DUMP_SZ - 8 - sizeof(panel_dump_res_t)];
} panel_dump_box_t;

#define PANEL_DUMP_TXT_SZ (PANEL_DUMP_SZ - 8 - sizeof(panel_dump_res_t))

/*
 * Гейт. Зовётся из загрузчика ДО display_init() ровно один раз.
 *
 * enable = false - буфер помечается как "не снимали", и display_init() не
 * отправит в панель ни одного лишнего пакета. Это обычная загрузка: консоль
 * чужая, и разговаривать с матрицей на каждом включении незачем.
 *
 * В панель эта функция не пишет ничего и ничего не читает - только память.
 */
void panel_dump_request(bool enable);

/*
 * Готовый буфер. Всегда возвращает валидный указатель; смотреть надо на
 * magic/state. Оболочки только читают.
 */
const panel_dump_box_t *panel_dump_get();

#endif
