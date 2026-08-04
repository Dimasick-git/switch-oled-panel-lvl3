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

/*
 * Снятие карты вендорских регистров панели. Подключается из di.c (см. конец
 * файла), сам съём вызывается изнутри display_init().
 *
 * Почему .inl, а не отдельный .c: оба Makefile (корневой и nyx/Makefile)
 * набирают объектные файлы ЯВНЫМ списком OBJS, а не по маске - новый .c просто
 * не попадёт в сборку, пока его туда не впишут в двух местах. Makefile'ы на
 * этой машине трогать нельзя: в них сидят обёртки к переписанным на Python
 * утилитам (lz77/bin2c), без которых загрузчик не собирается вовсе, и любая
 * правка там - риск потерять сборку целиком. di.c уже присутствует в OBJS обоих
 * бинарей, поэтому подключение сюда даёт ровно то, что нужно: одна копия кода,
 * доступная и hekate, и Nyx, без единой строки в Makefile. Расширение .inl - не
 * выдумка, ровно так в этом же каталоге подключается di.inl.
 *
 * Практическое следствие: этот файл НЕ является отдельной единицей трансляции.
 * Не добавляйте panel_dump в OBJS - получите дубли символов.
 *
 * ---------------------------------------------------------------------------
 * БЕЗОПАСНОСТЬ ЗАГРУЗОЧНОГО ПУТИ
 * ---------------------------------------------------------------------------
 * Съём живёт внутри display_init(), то есть на самом чувствительном участке во
 * всей прошивке: зависнуть здесь - значит получить консоль, которая не грузится
 * и даже не показывает картинку. Отсюда четыре жёстких правила, которые нельзя
 * ломать при правках:
 *
 *  1. Ни одного бесконечного ожидания. Все чтения идут через
 *     display_dsi_read_ex(), у которого все три ожидания ограничены таймаутом
 *     (250/250/150 мс). Категорически нельзя звать здесь vblank-варианты
 *     (display_dsi_vblank_read/_write): внутри них _display_dsi_wait_vblank()
 *     крутит display_wait_interrupt() БЕЗ таймаута, а в этой точке загрузки
 *     кадры по DSI ещё не идут (DC_DISP_DISP_WIN_OPTIONS.DSI_ENABLE выставляет
 *     только display_init_window_a_pitch()) - ждать пришлось бы вечно.
 *  2. Общий бюджет времени. Даже с таймаутами молчащая панель растянула бы 176
 *     чтений на пару минут чёрного экрана. Обход прерывается по PD_BUDGET_US и
 *     честно пишет об этом в отчёт.
 *  3. Возврат замка на любом исходе. Между снятием и возвратом в функции нет ни
 *     одного return: чтения только помечают ошибку в структуре, буфер отчёта при
 *     переполнении молча перестаёт расти, обход выходит по break, а не по
 *     return. Не вставляйте сюда return/goto наружу.
 *  4. Проверка идентификатора панели ДО первого пакета. Регистр 0xE2 - вендорское
 *     расширение Samsung; на LCD-панелях Erista/Mariko его нет, и запись туда
 *     попала бы в чужую команду.
 *
 * И пятое, снаружи: без зажатого VOL+ сюда вообще не заходят - см.
 * panel_dump_request(). Обычная загрузка не отправляет в панель ни байта.
 */

#include "panel_dump.h"
#include <mem/heap.h>

// Os, а не O2: код лежит в hekate.bin, у которого потолок размера почти выбран.
#pragma GCC push_options
#pragma GCC optimize ("Os")

#define PD_REG_FIRST 0x50  // Начало вендорского диапазона.
#define PD_REG_LAST  0xFF
#define PD_REG_CNT   (PD_REG_LAST - PD_REG_FIRST + 1)
/*
 * СКОЛЬКО БАЙТ ПРОСИМ У РЕГИСТРА ПРИ ОБХОДЕ.
 *
 * Было 8, и первый удачный дамп показал, что этого мало. При открытом третьем
 * уровне 41 регистр отдал настоящее содержимое, но мы увидели только начало
 * каждого. А самое интересное там как раз структурное: C1/C3/C5 идут одинаковым
 * узором с разными числами (20/32/34) — очень похоже на три набора параметров
 * под три режима, и обрывать их на восьмом байте бессмысленно.
 *
 * 64 байта — компромисс. Больше делать нельзя без оглядки: каждый байт это
 * время на шине, а весь обход зажат бюджетом (см. PD_BUDGET_US), и вылет за
 * него оборвёт съём на середине.
 */
#define PD_RD_LEN    64
#define PD_LOCK_LEN  10    // Замок 0xE2 = пять 16-битных групп.

/*
 * Бюджет времени на обход.
 *
 * Живая панель отвечает сразу, и всё чтение упирается в фиксированные 5 мс
 * "подождать ответ" внутри display_dsi_read_ex(): 176 регистров это около 0.9 с.
 * Мёртвая (или закрывшаяся) панель - другое дело: каждое чтение выбирает свои
 * таймауты целиком, до ~0.65 с, и обход растянулся бы примерно на две минуты
 * чёрного экрана. Пользователь за это время успеет решить, что консоль сдохла,
 * и выдернуть питание посреди открытого замка.
 *
 * Четыре секунды покрывают полный обход живой панели с четырёхкратным запасом,
 * а мёртвую обрывают заметно раньше, чем человек начнёт нервничать.
 */
/* Бюджет поднят с 4 до 8 секунд вместе с длиной чтения: байт стало вдевятеро
 * больше, и прежний потолок обрывал бы обход на середине — а именно хвосты
 * регистров нас теперь и интересуют. Восемь секунд чёрного экрана при съёме по
 * кнопке терпимы; это не загрузочный путь, а осознанное действие. */
#define PD_BUDGET_US 8000000

/*
 * Порог, начиная с которого одинаковый однобайтовый ответ считается дежурной
 * отпиской, а не содержимым. На 176 регистрах настоящее совпадение значений у
 * восьми разных регистров практически невероятно, а отписка повторяется
 * десятками. Порог намеренно не 2-3, чтобы не заклеймить реальные данные.
 */
#define PD_STUB_MIN_HITS 8

typedef struct _pd_res_t
{
	u8 type;              // Код типа ответного пакета MIPI. 0 = ответа не было.
	u8 len;               // Сколько байт реально отдала панель.
	u8 err;               // 1 = чтение провалилось (нет ответа / ACK_ERROR).
	u8 data[PD_RD_LEN];
} pd_res_t;

// Общий с Nyx буфер по фиксированному адресу (почему так - см. memory_map.h).
static volatile panel_dump_box_t *_pd_box = (panel_dump_box_t *)PANEL_DUMP_ADDR;

// Запрошен ли съём. Ставится из main.c до display_init(), гасится после съёма:
// одна загрузка - один дамп, повторный проход display_init() панель не трогает.
static bool _pd_requested = false;

// Курсор по текстовому буферу отчёта.
static char *_pd_txt = NULL;
static u32   _pd_pos = 0;
static u32   _pd_max = 0;

/*
 * Свой мини-форматтер, а не s_printf: sprintf.c входит в список объектов только
 * у Nyx, у hekate его нет, а Makefile трогать нельзя. Нужны ровно три
 * примитива: строка, hex и десятичное число.
 */
static void _pd_puts(const char *s)
{
	if (!_pd_txt)
		return;

	u32 len = strlen(s);
	if ((_pd_pos + len) >= (_pd_max - 1))
		return;

	memcpy(_pd_txt + _pd_pos, s, len);
	_pd_pos += len;
	_pd_txt[_pd_pos] = 0;
}

static void _pd_hex(u32 val, u32 digits)
{
	static const char hexdig[] = "0123456789ABCDEF";
	char tmp[9];

	if (digits > 8)
		digits = 8;

	for (u32 i = 0; i < digits; i++)
		tmp[digits - 1 - i] = hexdig[(val >> (i * 4)) & 0xF];
	tmp[digits] = 0;

	_pd_puts(tmp);
}

static void _pd_dec(u32 val)
{
	char tmp[11];
	u32 i = sizeof(tmp) - 1;

	tmp[i] = 0;
	if (!val)
	{
		_pd_puts("0");
		return;
	}

	while (val && i)
	{
		tmp[--i] = '0' + (val % 10);
		val /= 10;
	}

	_pd_puts(&tmp[i]);
}

static void _pd_prn_bytes(const u8 *buf, u32 len)
{
	for (u32 i = 0; i < len; i++)
	{
		_pd_hex(buf[i], 2);
		_pd_puts(" ");
	}
}

static const char *_pd_type_name(u8 type)
{
	switch (type)
	{
	case GEN_LONG_RD_RES:         return "GEN_LONG";
	case DCS_LONG_RD_RES:         return "DCS_LONG";
	case GEN_1_BYTE_SHORT_RD_RES: return "GEN_1B  ";
	case DCS_1_BYTE_SHORT_RD_RES: return "DCS_1B  ";
	case GEN_2_BYTE_SHORT_RD_RES: return "GEN_2B  ";
	case DCS_2_BYTE_SHORT_RD_RES: return "DCS_2B  ";
	case ACK_ERROR_RES:           return "ACK_ERR ";
	default:                      return "NONE    ";
	}
}

/*
 * Замок 0xE2 читается как 5 групп по 2 байта. Ключ 5A = группа открыта,
 * A5 = закрыта. Заводское состояние: 5A5A A5A5 A5A5 A500 A500, то есть открыт
 * только первый уровень. Судим по первому байту группы: у групп 4 и 5 второй
 * байт заводом выставлен в 00, а не в парный ключ, и по нему судить нельзя.
 */
static bool _pd_lvl_open(const u8 *lock, u32 lvl)
{
	return lock[lvl * 2] == 0x5A;
}

static void _pd_prn_lock(const char *tag, const u8 *lock, bool ok)
{
	_pd_puts(tag);
	_pd_puts(": ");
	if (!ok)
	{
		_pd_puts("<READ FAILED>\n");
		return;
	}

	_pd_prn_bytes(lock, PD_LOCK_LEN);
	_pd_puts("\n          LVL1=");
	_pd_puts(_pd_lvl_open(lock, 0) ? "OPEN"   : "LOCKED");
	_pd_puts(" LVL2=");
	_pd_puts(_pd_lvl_open(lock, 1) ? "OPEN"   : "LOCKED");
	_pd_puts(" LVL3=");
	_pd_puts(_pd_lvl_open(lock, 2) ? "OPEN"   : "LOCKED");
	_pd_puts(" (grp4=");
	_pd_puts(_pd_lvl_open(lock, 3) ? "OPEN"   : "LOCKED");
	_pd_puts(" grp5=");
	_pd_puts(_pd_lvl_open(lock, 4) ? "OPEN"   : "LOCKED");
	_pd_puts(")\n");
}

// Строка отчёта по одному регистру: номер, тип ответа, длина, сами байты.
static void _pd_prn_entry(u8 reg, const pd_res_t *res, const u8 *data)
{
	u32 len = res->err ? 0 : res->len;

	_pd_hex(reg, 2);
	_pd_puts("  ");
	_pd_puts(_pd_type_name(res->type));
	_pd_puts("  ");
	if (len < 10)
		_pd_puts(" ");
	_pd_dec(len);
	_pd_puts("  ");
	_pd_prn_bytes(data, len);
}

// Одно чтение регистра с сохранением типа пакета и реальной длины ответа.
static void _pd_read_reg(u8 reg, u8 *buf, u32 want, pd_res_t *res)
{
	u8  type = 0;
	u32 rlen = 0;

	memset(buf, 0, want);

	/*
	 * Именно обычный (не vblank) вариант: мы находимся внутри display_init(),
	 * DSI сконфигурирован как host, кадры ещё не идут. Vblank-вариант здесь
	 * повесил бы загрузку намертво - он ждёт прерывания конца кадра без
	 * таймаута, а кадров нет. Все ожидания этого варианта ограничены.
	 */
	int err = display_dsi_read_ex(reg, want, buf, &type, &rlen);

	if (res)
	{
		res->err  = err ? 1 : 0;
		res->type = type;
		res->len  = (u8)MIN(rlen, want);
	}
}

/*
 * Собственно съём. Вызывается ТОЛЬКО из _pd_capture(), то есть изнутри
 * display_init() и только по нажатому VOL+.
 *
 * txt/txt_size - буфер отчёта (всегда 0-терминирован), res - краткий итог.
 * Возвращает PANEL_DUMP_ST_*.
 */
static u32 _pd_run(char *txt, u32 txt_size, panel_dump_res_t *res)
{
	u8 lock_before[PD_LOCK_LEN];
	u8 lock_after[PD_LOCK_LEN];
	u8 lock_final[PD_LOCK_LEN];
	u8 buf16[PD_RD_LEN > 16 ? PD_RD_LEN : 16];
	bool ok_before, ok_after, ok_final;
	pd_res_t r_lock, r_f2, r_60, r_68;
	pd_res_t *regs = NULL;
	u32 t_start = get_tmr_us();

	// Итог заполняем всегда, чтобы оболочка не читала мусор при ошибке.
	memset(res, 0, sizeof(panel_dump_res_t));

	res->panel_id     = display_get_decoded_panel_id();
	res->panel_id_raw = display_get_verbose_panel_id();
	res->reg_total    = PD_REG_CNT;

	/*
	 * Замок 0xE2 - вендорское расширение Samsung. На LCD-панелях Erista/Mariko
	 * этого регистра нет, и запись туда попадёт в чужую команду. Поэтому на
	 * чужой панели выходим ДО первого пакета, ничего не отправив.
	 */
	if (res->panel_id != PANEL_SAM_AMS699VC01)
		return PANEL_DUMP_ST_NOPANEL;

	/*
	 * Таблица ответов - в куче, а не на стеке: стек загрузчика к этому моменту
	 * уже переставлен под IPL и рассчитан на 4 КБ (pivot_stack в ipl_main), а
	 * тут почти 2 КБ одним куском. Куча к моменту display_init() уже поднята -
	 * heap_init() в ipl_main идёт раньше.
	 */
	regs = (pd_res_t *)malloc(sizeof(pd_res_t) * PD_REG_CNT);
	if (!regs)
		return PANEL_DUMP_ST_NOMEM;
	memset(regs, 0, sizeof(pd_res_t) * PD_REG_CNT);

	_pd_txt = txt;
	_pd_max = txt_size;
	_pd_pos = 0;
	_pd_txt[0] = 0;

	_pd_puts("hekate panel dump - Samsung AMS699VC01\n");
	_pd_puts("Taken during display_init(), before video starts.\n");
	_pd_puts("Panel ID decoded: ");
	_pd_hex(res->panel_id, 4);
	_pd_puts("\nPanel ID raw:     ");
	_pd_hex(res->panel_id_raw, 6);
	_pd_puts("\n\n");

	// --- а) Состояние замка ДО. -------------------------------------------
	_pd_read_reg(MIPI_DCS_PRIV_SM_SET_REGS_LOCK, lock_before, PD_LOCK_LEN, &r_lock);
	ok_before = !r_lock.err && r_lock.len >= PD_LOCK_LEN;
	_pd_puts("Lock 0xE2 reply type: ");
	_pd_puts(_pd_type_name(r_lock.type));
	_pd_puts(" len ");
	_pd_dec(r_lock.err ? 0 : r_lock.len);
	_pd_puts("\n");
	_pd_prn_lock("BEFORE  ", lock_before, ok_before);
	_pd_puts("\n");

	res->lock_before_ok = ok_before;
	res->lvl3_before    = ok_before && _pd_lvl_open(lock_before, 2);

	/*
	 * --- б) Снятие замка: E2 5A 5A 5A 5A 5A 5A. --------------------------
	 *
	 * hekate в display_init() шлёт только 4 параметра (E2 5A 5A 5A 5A) - ей
	 * хватает второго уровня, где живёт ELVSS. Третий уровень требует шести.
	 *
	 * Как считается пакет DCS long write для шести параметров:
	 *   payload = CMD + параметры = 1 + 6 = 7 байт, значит Word Count = 7.
	 *   Заголовок = (WC << 8) | MIPI_DSI_DCS_LONG_WRITE(0x39) = 0x739.
	 *   (у hekate для 4 параметров WC = 5, отсюда её 0x539)
	 * Разбивка на 32-битные слова, little-endian, после заголовка:
	 *   слово 1 = E2 5A 5A 5A -> 0x5A5A5AE2
	 *   слово 2 = 5A 5A 5A 00 -> 0x005A5A5A  (последний байт - паддинг до слова)
	 * Ровно эти три слова и формирует display_dsi_write() при len = 6, поэтому
	 * руками в DSI_WR_DATA не лезем. Опять же обычный вариант, не vblank:
	 * ожидание завершения записи здесь ограничено таймауто в 250 мс.
	 */
	u8 unlock_all[6] = { 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A };
	display_dsi_write(MIPI_DCS_PRIV_SM_SET_REGS_LOCK, sizeof(unlock_all), unlock_all);
	usleep(10000);

	_pd_puts("Unlock written: E2 5A 5A 5A 5A 5A 5A (DCS long write, WC=7, hdr 0x739)\n");

	// --- в) Состояние замка ПОСЛЕ. ----------------------------------------
	_pd_read_reg(MIPI_DCS_PRIV_SM_SET_REGS_LOCK, lock_after, PD_LOCK_LEN, &r_lock);
	ok_after = !r_lock.err && r_lock.len >= PD_LOCK_LEN;
	_pd_prn_lock("AFTER   ", lock_after, ok_after);

	res->lock_after_ok = ok_after;
	res->lvl2_open     = ok_after && _pd_lvl_open(lock_after, 1);
	res->lvl3_open     = ok_after && _pd_lvl_open(lock_after, 2);

	_pd_puts("VERDICT: LVL2 ");
	_pd_puts(res->lvl2_open ? "UNLOCKED" : "STILL LOCKED");
	_pd_puts(", LVL3 ");
	_pd_puts(res->lvl3_open ? "UNLOCKED" : "STILL LOCKED");
	_pd_puts("\n\n");

	// --- г) Прицельные регистры. ------------------------------------------
	_pd_puts("--- Targeted registers ---\n");
	_pd_puts("REG TYPE      LEN DATA\n");

	// 0xF2 просим с запасом в 16 байт: если третий уровень открылся, регистр
	// частоты у этого семейства заведомо длиннее восьми байт.
	_pd_read_reg(0xF2, buf16, 16, &r_f2);
	_pd_prn_entry(0xF2, &r_f2, buf16);
	_pd_puts("\n");

	_pd_read_reg(0x60, buf16, 8, &r_60);
	_pd_prn_entry(0x60, &r_60, buf16);
	_pd_puts("\n");

	_pd_read_reg(0x68, buf16, 8, &r_68);
	_pd_prn_entry(0x68, &r_68, buf16);
	_pd_puts("\n\n");

	/*
	 * --- д) Обход всего вендорского диапазона. ----------------------------
	 * Выход из цикла - только break: до возврата замка ниже мы обязаны дойти
	 * при любом исходе.
	 */
	u32 swept = 0;
	bool budget_hit = false;
	for (u32 i = 0; i < PD_REG_CNT; i++)
	{
		// Бюджет проверяем ДО чтения: одно чтение молчащей панели стоит до
		// 0.65 с, и проверка после него дала бы перебег на целое чтение.
		if ((get_tmr_us() - t_start) > PD_BUDGET_US)
		{
			budget_hit = true;
			break;
		}

		u8 reg = PD_REG_FIRST + i;
		_pd_read_reg(reg, buf16, PD_RD_LEN, &regs[i]);
		memcpy(regs[i].data, buf16, PD_RD_LEN);
		swept++;
	}

	res->reg_cnt = swept;

	/*
	 * --- е) Возврат замка. ------------------------------------------------
	 * Между снятием (пункт б) и этим местом нет ни одного выхода из функции:
	 * все чтения лишь пишут признак ошибки в структуру и идут дальше, буфер
	 * отчёта при переполнении молча перестаёт расти, обход выходит по break.
	 * Так замок возвращается на любом пути, включая полностью провалившийся
	 * обход и обход, обрезанный по бюджету времени.
	 *
	 * Первый уровень оставляем открытым (5A 5A) - он и был открыт заводом,
	 * закрывать его = уходить от исходного состояния.
	 */
	u8 relock[6] = { 0x5A, 0x5A, 0xA5, 0xA5, 0xA5, 0xA5 };
	display_dsi_write(MIPI_DCS_PRIV_SM_SET_REGS_LOCK, sizeof(relock), relock);
	usleep(10000);

	_pd_read_reg(MIPI_DCS_PRIV_SM_SET_REGS_LOCK, lock_final, PD_LOCK_LEN, &r_lock);
	ok_final = !r_lock.err && r_lock.len >= PD_LOCK_LEN;

	res->lock_final_ok = ok_final;
	res->relock_ok     = ok_final && !_pd_lvl_open(lock_final, 2);

	/*
	 * --- Поиск дежурной отписки. -----------------------------------------
	 * Панель на закрытый или несуществующий регистр отвечает одним и тем же
	 * однобайтовым пакетом. Если не отсеять его явно, десятки строк выглядят
	 * как "содержимое" - на этом уже дважды объявляли ложную победу.
	 * Поэтому считаем частоту однобайтовых ответов по факту, а не по догадке.
	 */
	u32 *hist = (u32 *)zalloc(256 * sizeof(u32)); // 1K на стеке hekate - перебор.
	u32 stub_val = 0, stub_hits = 0;

	if (hist)
	{
		for (u32 i = 0; i < swept; i++)
			if (!regs[i].err && regs[i].len == 1)
				hist[regs[i].data[0]]++;

		for (u32 v = 0; v < 256; v++)
		{
			if (hist[v] > stub_hits)
			{
				stub_hits = hist[v];
				stub_val  = v;
			}
		}

		free(hist);
	}

	bool have_stub = stub_hits >= PD_STUB_MIN_HITS;

	res->have_stub = have_stub;
	res->stub_val  = (u8)stub_val;
	res->stub_hits = stub_hits;

	_pd_puts("--- Sweep ");
	_pd_hex(PD_REG_FIRST, 2);
	_pd_puts("..");
	_pd_hex(PD_REG_LAST, 2);
	_pd_puts(", ");
	_pd_dec(PD_RD_LEN);
	_pd_puts(" bytes requested per register ---\n");

	if (budget_hit)
	{
		_pd_puts("!! Sweep cut short by the time budget after ");
		_pd_dec(swept);
		_pd_puts(" of ");
		_pd_dec(PD_REG_CNT);
		_pd_puts(" registers.\n"
			"   The panel was answering far slower than a live one does,\n"
			"   so the remaining registers were skipped and the lock restored.\n");
	}

	if (have_stub)
	{
		_pd_puts("Boilerplate 1-byte reply detected: ");
		_pd_hex(stub_val, 2);
		_pd_puts(", seen ");
		_pd_dec(stub_hits);
		_pd_puts(" times.\nLines marked <STUB> carry this byte and are NOT register contents.\n");
	}
	else
	{
		_pd_puts("No boilerplate 1-byte reply found (top 1-byte value ");
		_pd_hex(stub_val, 2);
		_pd_puts(" seen ");
		_pd_dec(stub_hits);
		_pd_puts(" times, threshold ");
		_pd_dec(PD_STUB_MIN_HITS);
		_pd_puts(").\n");
	}
	_pd_puts("\nREG TYPE      LEN DATA\n");

	u32 real_cnt = 0;
	for (u32 i = 0; i < swept; i++)
	{
		u8 reg = PD_REG_FIRST + i;
		bool is_stub = have_stub && !regs[i].err && regs[i].len == 1 && regs[i].data[0] == stub_val;

		_pd_prn_entry(reg, &regs[i], regs[i].data);

		// Разделяем "панель прислала пакет ошибки" и "не ответила вовсе":
		// первое означает, что регистр адресован, но чтение запрещено.
		if (regs[i].err)
			_pd_puts(regs[i].type == ACK_ERROR_RES ? " <ACK ERROR>" : " <NO REPLY>");
		else if (is_stub)
			_pd_puts(" <STUB>");
		else
			real_cnt++;

		_pd_puts("\n");
	}

	res->real_cnt = real_cnt;

	_pd_puts("\nRegisters with a reply that is not the boilerplate: ");
	_pd_dec(real_cnt);
	_pd_puts(" of ");
	_pd_dec(swept);
	_pd_puts(" read\n\n");

	_pd_puts("--- Lock restored ---\n");
	_pd_puts("Relock written: E2 5A 5A A5 A5 A5 A5\n");
	_pd_prn_lock("RESTORED", lock_final, ok_final);
	_pd_puts("Lock restore ");
	_pd_puts(res->relock_ok ? "OK" : "NOT CONFIRMED");
	_pd_puts("\n");

	res->us_spent = get_tmr_us() - t_start;

	_pd_puts("Time spent: ");
	_pd_dec(res->us_spent / 1000);
	_pd_puts(" ms\n");

	res->txt_len = _pd_pos;

	free(regs);

	_pd_txt = NULL;
	_pd_pos = 0;
	_pd_max = 0;

	return PANEL_DUMP_ST_DONE;
}

/*
 * Точка входа из display_init(). Возвращается мгновенно и без единого пакета,
 * если дамп не запрашивали - именно так выглядит любая обычная загрузка.
 */
static void _pd_capture()
{
	if (!_pd_requested)
		return;

	// Одна загрузка - один дамп. display_init() может пройти повторно (например,
	// после экрана низкого заряда), и второй разговор с панелью нам не нужен.
	_pd_requested = false;

	_pd_box->state = _pd_run((char *)_pd_box->txt, PANEL_DUMP_TXT_SZ,
							 (panel_dump_res_t *)&_pd_box->res);
}

void panel_dump_request(bool enable)
{
	/*
	 * Буфер размечаем ВСЕГДА, даже когда дамп не просили: DRAM после холодного
	 * старта - случайный мусор, и без явной метки оболочка не отличит "дампа не
	 * было" от совпавшей случайно магии. Пакетов в панель тут не отправляется -
	 * это чистая работа с памятью.
	 */
	_pd_box->magic = PANEL_DUMP_MAGIC;
	_pd_box->state = PANEL_DUMP_ST_SKIPPED;
	_pd_box->txt[0] = 0;
	memset((void *)&_pd_box->res, 0, sizeof(panel_dump_res_t));

	_pd_requested = enable;
}

const panel_dump_box_t *panel_dump_get()
{
	return (const panel_dump_box_t *)_pd_box;
}

#pragma GCC pop_options
