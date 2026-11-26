/**
 * @file test_arbiter_core.c
 * @brief Host-тест чистой логики арбитража (без ESP-IDF/FreeRTOS).
 *
 * Сборка и запуск (Windows, MSYS2 MinGW; из корня проекта):
 *   gcc -std=c11 -Wall -Wextra -Werror -O2 -I shared -I receiver/main `
 *       tools/test_arbiter_core.c receiver/main/arbiter_core.c -o tools/test_arbiter_core.exe
 *   .\tools\test_arbiter_core.exe
 *
 * Проверяется главное: победитель определяется по времени нажатия
 * (t_arrival - press_age_ms), а не по порядку прилёта кадров, повторы не
 * создают новых кандидатов, окно закрывается по таймауту, а режим викторины
 * игнорирует всё после победителя.
 */

#include <stdio.h>
#include <string.h>

#include "arbiter_core.h"

static int s_failures;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                     \
            s_failures++;                                                              \
        }                                                                              \
    } while (0)

/** База времени теста, мкс. */
#define T0 (1000 * 1000)

/** Тестовые MAC-адреса: 02:00:00:00:00:NN. */
static void test_mac(uint8_t mac[BUTTON_MAC_LEN], int index)
{
    memset(mac, 0, BUTTON_MAC_LEN);
    mac[0] = 0x02;
    mac[5] = (uint8_t)index;
}

/** Собрать пакет нажатия: seq, возраст нажатия (мс), батарея. */
static button_packet_t make_packet(uint16_t seq, uint16_t press_age_ms, uint16_t battery_mv,
                                   const uint8_t mac[BUTTON_MAC_LEN])
{
    button_packet_t packet;

    memset(&packet, 0, sizeof(packet));
    memcpy(packet.device_id, mac, BUTTON_MAC_LEN);
    packet.event = (uint8_t)BUTTON_EVENT_PRESS;
    packet.seq = seq;
    packet.battery_mv = battery_mv;
    packet.press_age_ms = press_age_ms;
    button_packet_seal(&packet);
    return packet;
}

/**
 * @brief Победитель - по времени нажатия, а не по времени прилёта.
 *
 * Кнопка 1 нажата в T0, но её кадр пришёл позже (age = 200 мс, пришёл в
 * T0 + 200 мс). Кнопка 2 нажата на 5 мс позже, но её кадр пришёл раньше
 * (age = 185 мс, пришёл в T0 + 190 мс). Раньше всех нажата кнопка 1.
 */
static void test_order_by_press_not_arrival(void)
{
    arb_core_t core;
    uint8_t mac1[BUTTON_MAC_LEN];
    uint8_t mac2[BUTTON_MAC_LEN];
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];

    test_mac(mac1, 1);
    test_mac(mac2, 2);
    arb_core_init(&core, 80, true, 0, 200);

    /* Первым приходит кадр от второй кнопки и открывает окно. */
    const button_packet_t p2 = make_packet(10, 185, 3300, mac2);
    CHECK(arb_core_add(&core, mac2, &p2, -50, T0 + 190 * 1000) == ARB_CORE_ADD_NEW);
    CHECK(core.deadline_us == T0 + 190 * 1000 + 80 * 1000);
    CHECK(!arb_core_decide_due(&core, T0 + 200 * 1000));

    /* Через 10 мс приходит кадр от первой кнопки - она нажата раньше. */
    const button_packet_t p1 = make_packet(20, 200, 3250, mac1);
    CHECK(arb_core_add(&core, mac1, &p1, -55, T0 + 200 * 1000) == ARB_CORE_ADD_NEW);
    CHECK(core.count == 2);

    CHECK(arb_core_decide_due(&core, T0 + 270 * 1000)); /* 190 + 80 */
    const size_t count = arb_core_decide(&core, T0 + 271 * 1000, out, ARB_CORE_MAX_CANDIDATES);
    CHECK(count == 2);
    CHECK(memcmp(out[0].mac, mac1, BUTTON_MAC_LEN) == 0); /* нажата раньше -> победитель */
    CHECK(out[0].press_us == T0);
    CHECK(out[0].battery_mv == 3250);
    CHECK(memcmp(out[1].mac, mac2, BUTTON_MAC_LEN) == 0);
    CHECK(out[1].press_us == T0 + 5000);
}

/** Повтор отправки (тот же seq) уточняет время нажатия, но не создаёт кандидата. */
static void test_retry_is_duplicate(void)
{
    arb_core_t core;
    uint8_t mac[BUTTON_MAC_LEN];
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];

    test_mac(mac, 3);
    arb_core_init(&core, 80, false, 0, 200);

    const button_packet_t first = make_packet(7, 200, 3200, mac);
    CHECK(arb_core_add(&core, mac, &first, -60, T0 + 200 * 1000) == ARB_CORE_ADD_NEW);
    CHECK(core.cand[0].press_us == T0);

    /* Вторая попытка: кадр пришёл на 22 мс позже, возраст пересчитан. */
    const button_packet_t retry = make_packet(7, 222, 3200, mac);
    CHECK(arb_core_add(&core, mac, &retry, -60, T0 + 222 * 1000) == ARB_CORE_ADD_DUPLICATE);
    CHECK(core.count == 1);
    CHECK(core.cand[0].press_us == T0); /* время нажатия не «уехало» */

    /* Третья попытка с чуть другим возрастом (округление) - всё ещё тот же кадр. */
    const button_packet_t retry2 = make_packet(7, 221, 3200, mac);
    CHECK(arb_core_add(&core, mac, &retry2, -60, T0 + 223 * 1000) == ARB_CORE_ADD_DUPLICATE);
    CHECK(core.count == 1);

    const size_t count = arb_core_decide(&core, T0 + 300 * 1000, out, ARB_CORE_MAX_CANDIDATES);
    CHECK(count == 1);
    CHECK(out[0].press_us == T0);
}

/**
 * @brief Десять кнопок, нажатых одновременно, в произвольном порядке прилёта.
 *
 * Приёмник должен выбрать кнопку с минимальным временем нажатия, а не первую,
 * чей кадр успел дойти.
 */
static void test_ten_nodes_random_arrival(void)
{
    static const int arrival_order[10] = {7, 2, 9, 0, 5, 3, 8, 1, 6, 4};
    arb_core_t core;
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];

    arb_core_init(&core, 80, true, 0, 200);

    for (int i = 0; i < 10; i++) {
        const int node = arrival_order[i];
        uint8_t mac[BUTTON_MAC_LEN];

        test_mac(mac, node);
        /* Нажатие node на node мс позже первого (node 0), но кадр пришёл в
         * порядке arrival_order: узел 7 - первым, узел 4 - последним. */
        const int64_t rx_us = T0 + 100 * 1000 + i * 1000;
        const int64_t press_us = T0 + node * 1000;
        const uint16_t press_age_ms = (uint16_t)((rx_us - press_us) / 1000);
        const button_packet_t packet = make_packet((uint16_t)(100 + node), press_age_ms, 3000, mac);

        CHECK(arb_core_add(&core, mac, &packet, -40, rx_us) == ARB_CORE_ADD_NEW);
    }
    CHECK(core.count == 10);

    const size_t count = arb_core_decide(&core, T0 + 400 * 1000, out, ARB_CORE_MAX_CANDIDATES);
    CHECK(count == 10);

    /* Порядок: по возрастанию времени нажатия, то есть node 0,1,2,... */
    for (size_t i = 0; i < count; i++) {
        uint8_t expected[BUTTON_MAC_LEN];

        test_mac(expected, (int)i);
        CHECK(memcmp(out[i].mac, expected, BUTTON_MAC_LEN) == 0);
    }
}

/** В режиме викторины после победителя раунд закрыт до arb_core_arm(). */
static void test_first_wins_lock_and_arm(void)
{
    arb_core_t core;
    uint8_t mac1[BUTTON_MAC_LEN];
    uint8_t mac2[BUTTON_MAC_LEN];
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];

    test_mac(mac1, 1);
    test_mac(mac2, 2);
    arb_core_init(&core, 80, true, 0, 200);

    const button_packet_t p1 = make_packet(1, 200, 3300, mac1);
    CHECK(arb_core_add(&core, mac1, &p1, -50, T0 + 200 * 1000) == ARB_CORE_ADD_NEW);
    CHECK(arb_core_decide(&core, T0 + 290 * 1000, out, ARB_CORE_MAX_CANDIDATES) == 1);
    CHECK(core.phase == ARB_CORE_PHASE_LOCKED);
    CHECK(core.round == 1);

    /* Нажатие следующего участника после победы игнорируется. */
    const button_packet_t p2 = make_packet(1, 260, 3300, mac2);
    CHECK(arb_core_add(&core, mac2, &p2, -50, T0 + 300 * 1000) == ARB_CORE_ADD_LATE);
    CHECK(core.count == 0);

    /* Новый раунд: приём снова работает. */
    arb_core_arm(&core, T0 + 400 * 1000);
    CHECK(core.round == 2);
    CHECK(core.phase == ARB_CORE_PHASE_COLLECTING);
    const button_packet_t p2b = make_packet(2, 100, 3300, mac2);
    CHECK(arb_core_add(&core, mac2, &p2b, -50, T0 + 500 * 1000) == ARB_CORE_ADD_NEW);
}

/** Автозапуск нового раунда после победы. */
static void test_auto_arm(void)
{
    arb_core_t core;
    uint8_t mac[BUTTON_MAC_LEN];
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];
    const int64_t lock_us = T0 + 300 * 1000;

    test_mac(mac, 1);
    arb_core_init(&core, 80, true, 1000, 200);

    const button_packet_t p = make_packet(1, 200, 3300, mac);
    CHECK(arb_core_add(&core, mac, &p, -50, T0 + 200 * 1000) == ARB_CORE_ADD_NEW);
    CHECK(arb_core_decide(&core, lock_us, out, ARB_CORE_MAX_CANDIDATES) == 1);

    CHECK(!arb_core_auto_arm_due(&core, lock_us + 999 * 1000));
    CHECK(arb_core_auto_arm_due(&core, lock_us + 1000 * 1000));
    CHECK(arb_core_next_event_us(&core, lock_us) == lock_us + 1000 * 1000);
}

/** Окно 0: решаем сразу, без ожидания (поведение «по порядку прилёта»). */
static void test_zero_window(void)
{
    arb_core_t core;
    uint8_t mac[BUTTON_MAC_LEN];
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];

    test_mac(mac, 4);
    arb_core_init(&core, 0, false, 0, 200);

    const button_packet_t p = make_packet(1, 120, 3100, mac);
    CHECK(arb_core_add(&core, mac, &p, -70, T0) == ARB_CORE_ADD_NEW);
    CHECK(arb_core_decide_due(&core, T0));
    CHECK(arb_core_decide(&core, T0, out, ARB_CORE_MAX_CANDIDATES) == 1);
    CHECK(out[0].press_us == T0 - 120 * 1000);
}

/**
 * @brief Дедупликация повторов по каждому устройству.
 *
 * Старая реализация хранила ОДИН слот (mac, seq) на всех: повторы десяти
 * кнопок вытесняли друг друга и печатались повторные символы.
 */
static void test_per_device_dedup(void)
{
    arb_core_t core;
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];

    arb_core_init(&core, 80, false, 0, 200);

    /* Три волны повторов: все кнопки шлют тот же seq, что и в первой попытке. */
    for (int wave = 0; wave < 3; wave++) {
        for (int node = 0; node < 10; node++) {
            uint8_t mac[BUTTON_MAC_LEN];

            test_mac(mac, node);
            const button_packet_t packet =
                make_packet((uint16_t)(50 + node), (uint16_t)(180 + wave * 22), 3000, mac);
            const arb_core_add_t result =
                arb_core_add(&core, mac, &packet, -40,
                             T0 + 180 * 1000 + wave * 22 * 1000 + node * 100);

            CHECK(result == ((wave == 0) ? ARB_CORE_ADD_NEW : ARB_CORE_ADD_DUPLICATE));
        }
    }
    CHECK(core.count == 10);

    /* Второе нажатие той же кнопки в том же окне (другой seq) - не новый символ. */
    {
        uint8_t mac[BUTTON_MAC_LEN];

        test_mac(mac, 3);
        const button_packet_t again = make_packet(200, 30, 3000, mac);
        CHECK(arb_core_add(&core, mac, &again, -40, T0 + 250 * 1000) == ARB_CORE_ADD_DUPLICATE);
        CHECK(core.count == 10);
    }

    CHECK(arb_core_decide(&core, T0 + 400 * 1000, out, ARB_CORE_MAX_CANDIDATES) == 10);
}

/** Равное время нажатия: выше тот, чей кадр пришёл раньше. */
static void test_tie_break_by_arrival(void)
{
    arb_core_t core;
    uint8_t mac_a[BUTTON_MAC_LEN];
    uint8_t mac_b[BUTTON_MAC_LEN];
    arb_core_candidate_t out[ARB_CORE_MAX_CANDIDATES];

    /* MAC старше у mac_b, но кадр от mac_a пришёл раньше - побеждает mac_a. */
    test_mac(mac_a, 9);
    test_mac(mac_b, 8);
    arb_core_init(&core, 80, false, 0, 200);

    const button_packet_t pa = make_packet(1, 100, 3000, mac_a);
    const button_packet_t pb = make_packet(1, 105, 3000, mac_b);

    CHECK(arb_core_add(&core, mac_a, &pa, -40, T0 + 100 * 1000) == ARB_CORE_ADD_NEW);
    CHECK(arb_core_add(&core, mac_b, &pb, -40, T0 + 105 * 1000) == ARB_CORE_ADD_NEW);
    CHECK(arb_core_decide(&core, T0 + 200 * 1000, out, ARB_CORE_MAX_CANDIDATES) == 2);
    CHECK(memcmp(out[0].mac, mac_a, BUTTON_MAC_LEN) == 0);
    CHECK(memcmp(out[1].mac, mac_b, BUTTON_MAC_LEN) == 0);
}

int main(void)
{
    static const struct {
        const char *name;
        void (*fn)(void);
    } tests[] = {
        { "order_by_press_not_arrival", test_order_by_press_not_arrival },
        { "retry_is_duplicate",         test_retry_is_duplicate },
        { "ten_nodes_random_arrival",   test_ten_nodes_random_arrival },
        { "first_wins_lock_and_arm",    test_first_wins_lock_and_arm },
        { "auto_arm",                   test_auto_arm },
        { "zero_window",                test_zero_window },
        { "per_device_dedup",           test_per_device_dedup },
        { "tie_break_by_arrival",       test_tie_break_by_arrival },
    };

    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        const int before = s_failures;
        tests[i].fn();
        printf("[%s] %s\n", (s_failures == before) ? "  ok  " : " FAIL ", tests[i].name);
    }

    if (s_failures == 0) {
        printf("%u test(s) passed\n", (unsigned)(sizeof(tests) / sizeof(tests[0])));
        printf("all arbiter_core tests passed\n");
        return 0;
    }
    printf("%d check(s) failed\n", s_failures);
    return 1;
}

