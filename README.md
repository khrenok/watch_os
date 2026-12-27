# SWOS — Smart Watch Operating System

Операционная система для смарт-часов на **ESP32** (классический Xtensa LX6)
с архитектурой «как в Android», собранная слоями:

| Слой | Аналог в Android | Статус |
|---|---|---|
| FreeRTOS (SMP, внутри ESP-IDF) | Linux kernel | есть (ядро) |
| RAII-обёртка C++17 над FreeRTOS | libc/bionic + POSIX API | **готова (этап 1)** |
| AUTOSAR-like модули (OS, COM, MEM, IO, WDG) | HAL / BSW | **готова (этап 2)** |
| Системные вызовы (граница доверия) | syscalls/binder | план |
| Рантайм Lua или WASM в отдельном таске | ART / app runtime | план |

Верхние слои строятся только поверх публичных API нижних: прикладной код
не имеет права звать сырой FreeRTOS, а модули не имеют права звать
обёртку ядра в обход своих границ.

## Структура репозитория

```
swos/
├── CMakeLists.txt              # корень проекта ESP-IDF
├── sdkconfig.defaults          # FREERTOS_HZ=1000, C++ без исключений
├── main/main.cpp               # демо этапа 2: пять модулей + lifecycle
├── tools/
│   ├── run_host_tests.sh       # все хост-тесты + smoke-компиляция main
│   └── test_harness.hpp        # общий CHECK/expect_panic для сьютов
└── components/
    ├── swos_rtos/              # ЭТАП 1: RAII-обёртка
    │   ├── include/swos/rtos/  # Task, Mutex, Semaphore, Queue, EventGroup,
    │   │                       # Timer, CriticalGuard, checks, chrono, panic
    │   ├── src/panic.cpp       # esp_system_abort / запись на хосте
    │   ├── host/               # фейк-ядро на std::thread для ПК-тестов
    │   │   ├── freertos/*.h    # сигнатуры API (совместимы с ESP-IDF)
    │   │   ├── freertos_fake_*.cpp  # таски/семафоры/очереди/таймеры
    │   │   └── stubs/esp_log.h      # заглушка для smoke-компиляции main
    │   └── test/               # 75 проверок + аудит утечек ядра
    ├── swos_os/                # ЭТАП 2: жизненный цикл
    │   └── include/swos/os/    # System (реестр модулей, bringup/shutdown),
    │                           # Module, reboot (Reason), статистика тасков
    ├── swos_com/               # ЭТАП 2: коммуникации
    │   └── include/swos/com/   # Dispatcher (отложенные колбеки, ISR-safe)
    │                           # Signal<T> (pub/sub, «последнее — лучшее»)
    ├── swos_mem/               # ЭТАП 2: память
    │   └── include/swos/mem/   # Pool<T,N> (пулы, RAII-хэндлы), heap_info
    ├── swos_io/                # ЭТАП 2: ножки и кнопки
    │   └── include/swos/io/    # Gpio (fake-банк на хосте), Button (антидребезг)
    └── swos_wdg/               # ЭТАП 2: супервизия
        └── include/swos/wdg/   # Checkpoint + Wdg (монитор, latch, grace)
```

У каждого модуля — свой `test/` с хост-тестами на фейк-ядре.

## Этап 1 — RAII-обёртка (известное)

**Panic вместо исключений.** `-fno-exceptions` + `SWOS_CHECK` на каждом
коде возврата ядра → `esp_system_abort()` с бэктрейсом. `[[noreturn]]` —
только на таргете; в host-сборке panic записывается в счётчик, тесты
проверяют, что misuse ловится.

**Task = jthread.** `spawn()` даёт move-only хэндл; деструктор join-ит по
протоколу «трамплин → done-семафор → park → владелец удаляет» — без
use-after-free и двойного удаления. `release()` — detach для демонов,
`park()` — вечная парковка текущего таска с сохранением стек-фрейма.

**Плоские сообщения.** `Queue<T>` и `Signal<T>` принимают только
trivially-copyable — ISR не умеет вызывать конструкторы, FreeRTOS
копирует элементы по значению. Это же правило унаследовано COM-слоем.

**Хост-тесты на настоящих потоках.** Фейк-ядро — это не заглушки, а
эмуляция семантики FreeRTOS на `std::thread`/`condition_variable`:
блокировки, таймауты и гонки проверяются по-настоящему (TSan чист).

## Этап 2 — AUTOSAR-like модули

Каждый модуль — независимый компонент ESP-IDF, header-only поверх
обёртки, со своим набором хост-тестов.

| Модуль | Ответственность | Ключевой механизм |
|---|---|---|
| **Os** | Реестр модулей, порядок инициализации, перезагрузка, стек-статистика | `System::bringup()` → init/start в порядке регистрации; `shutdown()` → stop в обратном. `register_task` публикует таски для `min_stack_bytes()` |
| **Com** | Уведомления между контекстами (task/ISR/timer → task) | `Dispatcher` — одна задача на все отложенные колбеки; `Signal<T>` — «последнее-лучшее» с коалесингом, publish без аллокаций, ISR-safe |
| **Mem** | Детерминированная память | `Pool<T, N>` — O(1) пул без фрагментации, freelist под critical section, RAII `make()`; `heap_info()` — телеметрия кучи IDF |
| **Io** | Ножки и кнопки | `Gpio` — input/output + подтяжки (fake-банк на хосте); `Button` — антидребезг 2×10 мс, click/long-press, опрос таймером |
| **Wdg** | Проверка живости | `Checkpoint::hit()` (atomic, ISR-safe); монитор сканирует, miss латчится и репортится один раз; grace по умолчанию = ещё один период |

### Контракт жизненного цикла

```
register_module(com, wdg, sensor, ui, sysmon)   # порядок = порядок сборки
System::bringup()   # init всех, затем start всех, в порядке регистрации
System::shutdown()  # stop в ОБРАТНОМ порядке: sysmon, ui, sensor, wdg, com
```

Обратный порядок — не украшение: UI отписывается от сигнала, пока COM ещё
жив (иначе диспетч допечатывал бы в мёртвого подписчика); sensor
останавливается до WDG; COM умирает последним и его drain-проход
происходит, пока сигнал ещё жив. Формальный контракт `Signal`: диспетчер
останавливается раньше сигналов — в демо это обеспечено порядком
остановки модулей и порядком членов `ComModule`.

### API в две минуты (этап 2)

```cpp
using namespace swos;

// --- Os: модуль с жизненным циклом ------------------------------------
class SensorModule final : public os::Module {
    const char *name() const override { return "sensor"; }
    void init()  override { ckpt_ = wdg_.register_checkpoint("sensor", 1000); }
    void start() override { task_ = std::make_unique<rtos::Task>(
        rtos::Task::spawn("sensor", 4096, rtos::Task::Prio::Normal, [&]{ run(); })); }
    void stop()  override { task_->join(); }
};

auto &sys = os::System::instance();
sys.register_module(sensor);
sys.bringup();            // теперь система работает
sys.shutdown();           // обратный порядок, все таски присоединены

// --- Com: сигнал с подписчиками в task-контексте ----------------------
com::Dispatcher dispatcher{16, "com_task"};
com::Signal<int> temp{dispatcher};
int slot = temp.subscribe([&](int v) { render(v); });  // контекст диспетчера
dispatcher.start();
temp.publish(42);        // из таска
temp.publish_isr(42, woken);  // из ISR — без аллокаций
dispatcher.stop();       // раньше, чем умрут сигналы

// --- Mem: пул вместо кучи ----------------------------------------------
mem::Pool<Msg, 8> pool;
auto p = pool.make(1u, 36.5f);   // unique_ptr с deleter'ом пула
if (pool.try_allocate() == nullptr) { /* перегруз: политика у вызывающего */ }

// --- Io: кнопка с антидребезгом ----------------------------------------
io::Gpio btn_pin{0, io::Dir::Input, io::Pull::Up};
io::Button boot{"btn_boot", btn_pin, /*active_low=*/true, 800,
                [] { on_click(); }, [] { on_long(); }};
boot.start();             // опрос каждые 10 мс

// --- Wdg: супервизия чекпоинтов ----------------------------------------
wdg::Wdg wdg{on_miss, this};                 // miss -> лог + os::request_reboot
auto *ckpt = wdg.register_checkpoint("sensor", 1000);
wdg.start();                                  // скан каждые 50 мс
for (;;) { work(); ckpt->hit(); }             // в supervisee
```

## Сборка

### ESP32 (ESP-IDF v5.x)

```bash
idf.py set-target esp32
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor   # демо: 5 модулей + lifecycle
```

### Хост-тесты (ESP-IDF не нужен)

```bash
bash tools/run_host_tests.sh            # все сьюты + smoke-компиляция main.cpp
TSAN=1 bash tools/run_host_tests.sh     # то же под ThreadSanitizer
```

Или вручную, по компоненту:

```bash
cd components/swos_com/test
make          # сборка + прогон
make asan     # тот же прогон под TSan
```

Флаги host-сборки (`-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra
-Werror`) намеренно повторяют тулчейн ESP-IDF.

## Статус проверок

- **4330 проверок** зелёные на хосте: rtos 75, os 41, com 73, mem 4051
  (из них 4000 — стресс-петли пула), io 49, wdg 41.
- **ThreadSanitizer: 0 предупреждений** во всех сьютах.
- **Аудит утечек ядра**: создано == удалено для тасков, очередей,
  семафоров, event groups и таймеров после каждого прогона.
- **Демо `main.cpp`** компилируется без warnings на хосте против
  фейк-ядра (smoke-цель runner-скрипта); полный линк с ESP-IDF —
  `idf.py build` на машине с установленным IDF.

## Ограничения текущей версии

- **Память причинённых паник**: на таргете panic не возвращается; на
  хосте — записывается и выполнение продолжается, поэтому все
  проверяемые ошибки сформулированы как «panic + безопасный возврат»
  (пул не пишет в freelist, Gpio не трогает банк, реестр не растёт).
- `Signal`: подписчики исполняются под мьютексом слотов — нельзя
  подписываться/отписываться на СВОЙ сигнал из его же колбека
  (deadlock); publish из колбека разрешён. Контракт времени жизни:
  диспетчер останавливается раньше, чем умирают его сигналы.
- `Wdg` этапа 2 — чисто программная супервизия (интеграция
  esp_task_wdt/RTC-WDT — в этапе BSP); miss-хэндлер обязан быть
  коротким: лог + `os::request_reboot()`.
- `Button` опрашивается программным таймером (10 мс) — без GPIO ISR;
  для «разбудить чип кнопкой из deep sleep» понадобится другая схема.
- `heap_info()` на хосте возвращает нули (нет IDF-кучи), на таргете —
  heap_caps.
- Причины перезагрузки (`RebootReason`) живут в RAM до этапа storage:
  персистентность через NVS/RTC — в roadmap.
- Фейк не эмулирует приоритетный шедулинг — семантика блокировок и
  таймаутов честная, порядок вытеснения нет.

## Roadmap

1. ~~AUTOSAR-like модули: Os, Com, Mem, Io, Wdg~~ — **готово (этап 2)**.
2. **Syscall-слой**: таблица индексированных вызовов (constexpr-registry),
   граница доверия для пользовательского кода, лимиты на вызовы.
3. **Рантайм Lua** (Lua 5.4) в отдельном таске `Prio::Realtime`:
   память через пул из `Mem`, лимит инструкций на syscall-вход.
   WASM (WAMR) — альтернатива, если Lua окажется тесен.
4. **BLE-стек + UI-фреймворк** (драйверы дисплея поверх `Io`),
   storage-модуль (NVS: персистентные причины ребутов, настройки).

## Лицензия

MIT — см. [LICENSE](LICENSE).
