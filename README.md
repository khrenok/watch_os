# SWOS — Smart Watch Operating System

Операционная система для смарт-часов на **ESP32** (классический Xtensa LX6)
с архитектурой «как в Android», собранная слоями:

| Слой | Аналог в Android | Статус |
|---|---|---|
| FreeRTOS (SMP, внутри ESP-IDF) | Linux kernel | есть (ядро) |
| RAII-обёртка C++17 над FreeRTOS | libc/bionic + POSIX API | **готова (этап 1)** |
| AUTOSAR-like модули (OS, COM, MEM, IO, WDG) | HAL / BSW | **готова (этап 2)** |
| Системные вызовы (граница доверия) | syscalls/binder | **готова (этап 3)** |
| Рантайм Lua или WASM в отдельном таске | ART / app runtime | план |

Верхние слои строятся только поверх публичных API нижних: прикладной код
не имеет права звать сырой FreeRTOS, а модули не имеют права звать
обёртку ядра в обход своих границ.

## Структура репозитория

```
swos/
├── CMakeLists.txt              # корень проекта ESP-IDF
├── sdkconfig.defaults          # FREERTOS_HZ=1000, C++ без исключений
├── main/main.cpp               # демо этапа 3: 6 модулей + гость через границу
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
    ├── swos_wdg/               # ЭТАП 2: супервизия
    │   └── include/swos/wdg/   # Checkpoint + Wdg (монитор, latch, grace)
    └── swos_syscall/           # ЭТАП 3: граница доверия
        └── include/swos/syscall/  # abi (Word/Request/Response/Status),
                                 # registry (constexpr-таблица вызовов),
                                 # table (capability-хэндлы, генерации),
                                 # gate (admission + бюджет вызовов),
                                 # builtins (13 вызовов над этапом 2),
                                 # client (типизированные стабы гостя)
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

## Этап 3 — системные вызовы: граница доверия

Непривилегированный код (будущий Lua/WASM-рантайм, виджеты, «приложения»)
не линкуется с ядром вообще: его весь мир — плоские слова и один
хук-переносчик. Слой собран из пяти частей:

| Часть | Файл | Ответственность |
|---|---|---|
| **ABI** | `abi.hpp` | `Word` (32 бита) = единый формат аргументов; `Request` — индекс вызова + 5 слов, `Response` — статус + 4 слова. Всё тривиально-копируемое: через границу не проходит ни один указатель, ни конструктор, ни исключение |
| **Registry** | `registry.hpp` | constexpr-таблица вызовов: каждая запись — {индекс, имя, handler}. `static_assert`-сеть на этапе компиляции ловит дубликаты, дыры в нумерации и null-хэндлеры. Индексы — часть гостевого ABI: только добавление в конец, перенумерация запрещена |
| **ObjectTable** | `table.hpp` | capability-хэндлы для публикуемых объектов: (индекс, поколение) в одном слове. Освободившийся слот инкрементирует поколение — «протухший» хэндл отдаёт `Invalid`, а не указатель на чужой объект |
| **Gate** | `gate.hpp` | приём вызовов: 1) идентичность — только зарегистрированные таски (регистрация только «за себя»); 2) бюджет — N вызовов в секунду на гостя, скользящее окно без таймеров; 3) dispatch вне критической секции гейта |
| **Builtins + Client** | `builtins.hpp`, `client.hpp` | 13 вызовов поверх этапа 2 (`ping`, `time_now_ms`, `uptime_ms`, `signal_*`, `queue_*`, `gpio_*`, `mem_pool_info`) и типизированные стабы гостя (`cl.ping(41) -> 42`) |

### Контракт границы

```
запрос:  {call, a0..a4}      — 6 слов, тривиально-копируемый
ответ:   {status, ret0..ret3} — 5 слов
статусы: Ok | NoEntry | Denied | NoMemory | Invalid | Busy | NotReady
```

Три жёстких правила, проверенных тестами:

- **Никаких паник от гостя.** Каждый хэндлер валидирует хэндлы через
  ObjectTable до первого разыменования; мусорные аргументы дают
  `Status::Invalid`, а не `esp_system_abort`. Тест-сюита бьёт по
  границе «дикими» хэндлами по всем 13 вызовам и требует ноль паник.
- **Никаких указателей кода через границу.** Подписки передают ИНДЕКС
  трамплина из таблицы рантайма (`sys::trampolines`): указатель
  функции не влезает в 32-битное слово, а индекс — это capability:
  ядро может вызвать только то, что рантайм сам опубликовал.
- **Гость не может задушить систему.** Бюджет вызовов на гостя
  (по умолчанию в демо — 50/сек): превышение = `Busy`. `queue_pop`
  зажимается сервером до 100 мс. Ни один путь через границу не
  блокирует гейт для остальных.

### API в две минуты (этап 3)

```cpp
using namespace swos::syscall;

// --- серверная сторона (ядро) -------------------------------------------
KernelCtx kctx;                                  // таблицы публикуемых объектов
Gate<4> gate;                                     // до 4 гостевых тасков
auto caller = [&](const Request &r) {
    return gate.invoke(r, BuiltinRegistry{}, &kctx);
};

Word sig_h  = kctx.signals.put(&temp_signal);     // публикация объектов
Word pin_h  = kctx.pins.put(&led);
Word queue_h = kctx.queues.put(&events);

// --- гостевая сторона (ненадёжный код) -----------------------------------
gate.register_guest(/*budget_per_second=*/50);   // только за себя
Client cl{caller};
auto pong = cl.ping(41);                          // -> {Ok, 42}
cl.signal_publish(sig_h, 3650);                   // 36.50 C
auto sub  = cl.signal_subscribe(sig_h, &on_temp, 0);
cl.gpio_write(pin_h, 1);
auto evt  = cl.queue_pop(queue_h, 100);           // {Ok, value} или Busy
cl.signal_unsubscribe(sub.value);
```

### Демо этапа 3 (`main.cpp`)

К составу этапа 2 добавлен шестой модуль `guest` — «песочница»
будущего рантайма: его таск получает только хук `Caller` и хэндлы,
мигает LED через `gpio_write`, читает температуру через подписку,
получает клики кнопки из опубликованной очереди, читает телеметрию
пула через `mem_pool_info` — и нарочно упирается в бюджетную стену,
каждый раз получая `Busy` и продолжая жить. Гость под чекпоинтом
WDG, как и все.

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

- **5734 проверки** зелёные на хосте: rtos 75, os 41, com 73, mem 4051
  (из них 4000 — стресс-петли пула), io 49, wdg 41, syscall 1404
  (ABI/реестр/таблицы/гейт/13 вызовов/стресс 4 гостевых тасков).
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
- **Syscall-граница этапа 3 — кооперативная, не аппаратная**: гость
  живёт в том же адресном пространстве и соблюдает дисциплину «только
  Client» по соглашению (как zx-приложения до MMU). Реальная изоляция
  — MPU-регионы или WASM — тема этапа 4/5; API границы уже готово к
  подмене транспорта (Caller-хук).
- `Signal<Word>` — единственный тип публикуемых сигналов: составные
  payload'ы потребуют отдельного вызова с копированием в буфер гостя.
- Подписки гостя исполняются в контексте диспетчера COM: трамплин
  обязан быть коротким и не звать syscalls (контракт `Signal`).
- Гейт хранит до `Gate<N>` гостей; бюджеты — скользящее окно в
  миллисекундах ядра (на хосте — фейк-тикер).
- Фейк не эмулирует приоритетный шедулинг — семантика блокировок и
  таймаутов честная, порядок вытеснения нет.

## Roadmap

1. ~~AUTOSAR-like модули: Os, Com, Mem, Io, Wdg~~ — **готово (этап 2)**.
2. ~~Syscall-слой~~ — **готово (этап 3)**: constexpr-registry, capability-хэндлы,
   гейт с бюджетами, 13 вызовов поверх этапа 2.
3. **Рантайм Lua** (Lua 5.4) в отдельном таске `Prio::Realtime`:
   память через пул из `Mem`, лимит инструкций на syscall-вход.
   WASM (WAMR) — альтернатива, если Lua окажется тесен.
4. **BLE-стек + UI-фреймворк** (драйверы дисплея поверх `Io`),
   storage-модуль (NVS: персистентные причины ребутов, настройки).

## Лицензия

MIT — см. [LICENSE](LICENSE).
