# Przewodnik po kodzie (po polsku)

Ten dokument tłumaczy cały projekt prostym językiem, plik po pliku, mniej więcej w kolejności, w jakiej
dane przez niego przepływają: od pliku z danymi, przez format wiadomości i order book, aż po trzy programy
sieciowe. Każde pojęcie z C++ i z sieci jest wyjaśnione jednym zdaniem przy pierwszym użyciu. Na końcu jest
lista rzeczy z C++, które warto powtórzyć przed rozmową. Fragmenty kodu są czasem skrócone (`...`) albo
ściśnięte w mniej linii; pełne wersje są w plikach, pod tymi samymi nazwami.

## 0. Obraz całości

Giełda wysyła zmiany order booka do wszystkich naraz przez **UDP multicast**. To szybkie, ale paczki mogą
ginąć. Dlatego każda wiadomość ma **numer sekwencyjny** (1, 2, 3, ...). Odbiorca, który zobaczy dziurę w
numeracji, wie, że coś zgubił i że jego księga jest od tej chwili błędna. Prosi wtedy osobny serwis giełdy
przez **TCP** (wolniejszy, ale niezawodny) o **snapshot**, czyli całą księgę wraz z numerem, do którego ona
sięga. Projekt buduje wszystkie trzy role:

```
plik dnia (79 mln aktualizacji) -> publisher --UDP multicast (gubi paczki)--> handler (Twoja księga)
                                        \                                       ^
                                         \--TCP (bez strat)--> snapshot_server --/ snapshot na żądanie (TCP)
```

- **publisher** udaje giełdę: czyta plik i wysyła aktualizacje.
- **snapshot_server** udaje serwis odzyskiwania giełdy: ma własną, zawsze kompletną księgę.
- **handler** to odbiorca (np. firma tradingowa): utrzymuje księgę mimo zgubionych paczek.
- **replay_bench** to ta sama księga bez sieci: benchmark, walidacja i sprawdzenie handlera.

Kod jest podzielony na **bibliotekę** (`include/mdfeed/*.hpp` to deklaracje, `src/*.cpp` to implementacje)
i **programy** w `apps/`, z których każdy ma własną funkcję `main`.

> **Nagłówek (`.hpp`)** to plik z deklaracjami: mówi, co istnieje (klasy, funkcje), żeby inne pliki mogły
> tego używać. **Plik źródłowy (`.cpp`)** zawiera implementacje, czyli jak to działa. Kompilator kompiluje
> każdy `.cpp` osobno, a **linker** skleja je w jeden program.

## 1. Dane: `tools/convert.py`

Dane to jeden dzień BTCUSDT z Tardis.dev, pobrany już w projekcie lob-microstructure-research jako Parquet.
Każdy wiersz mówi: „na tej cenie, po tej stronie, łączna wielkość wynosi teraz `amount`” (0 = poziom znika).

`convert.py` zamienia każdy wiersz na rekord binarny o stałym rozmiarze 32 bajtów:

- `seq` = numer wiersza + 1 (to będzie numer sekwencyjny publishera),
- `price` = cena / 0,1, czyli liczba całkowita **ticków** (tick = najmniejszy krok ceny, tu 0,1 USDT),
- `qty` = wielkość / 0,001, czyli liczba całkowita **lotów** (lot = najmniejszy krok wielkości, 0,001 BTC),
- `flags`: bit „wiersz snapshotu giełdy” i bit „ostatnia aktualizacja z tym znacznikiem czasu” (koniec
  **eventu**, czyli paczki zmian, którą Binance publikuje naraz).

Skrypt sprawdza, czy po podzieleniu cena i wielkość są naprawdę całkowite (błąd zaokrąglenia < 1e-6), i
przerywa z błędem, jeśli nie. Czyta dane kawałkami po 5 mln wierszy, żeby nie trzymać 79 mln w pamięci.
Jedna sztuczka: o tym, czy wiersz kończy event, decyduje **następny** wiersz, więc każdy kawałek jest czytany
z jednym wierszem zapasu. `tools/mdformat.py` opisuje ten sam układ bajtów w numpy (`RECORD`, `HEADER`).

## 2. Formaty binarne: `include/mdfeed/message.hpp`

To serce projektu: jak wygląda jedna aktualizacja, plik dnia, pakiet UDP i snapshot.

```cpp
#pragma once
namespace mdfeed {
using Price = std::int64_t;  // price in ticks (BTCUSDT: 1 tick = 0.1 USDT)
using Qty = std::int64_t;    // size in lots
using Seq = std::uint64_t;   // message sequence number, 1, 2, 3, ...
enum class Side : std::uint8_t { Bid = 0, Ask = 1 };
```

- **`#pragma once`**: nagłówek zostanie wklejony do danego pliku tylko raz, nawet jeśli jest dołączony
  (`#include`) kilka razy.
- **`namespace mdfeed`**: przestrzeń nazw, czyli „nazwisko” dla wszystkiego w projekcie (`mdfeed::Price`),
  żeby nie kolidować z nazwami z innych bibliotek.
- **`using Price = std::int64_t`**: alias typu, czyli nowa nazwa dla istniejącego typu. `std::int64_t` to
  liczba całkowita ze znakiem, zawsze dokładnie 64-bitowa.
- **Dlaczego ceny jako liczby całkowite**: `0.1 + 0.2` w liczbach zmiennoprzecinkowych (`double`) nie jest
  dokładnie `0.3`, więc dwie „równe” ceny mogłyby się różnić. Liczba ticków jest zawsze dokładna i może być
  indeksem tablicy.
- **`enum class Side : std::uint8_t`**: typ wyliczeniowy z dwiema wartościami, zapisany na 1 bajcie;
  „`class`” znaczy, że trzeba pisać `Side::Bid` i że nie da się go przypadkiem pomylić z liczbą.

```cpp
inline constexpr std::uint8_t kFlagSnapshot = 1U << 0;
inline constexpr std::uint8_t kFlagEndOfEvent = 1U << 1;
```

- **`constexpr`**: wartość znana już podczas kompilacji (stała, nie zajmuje czasu w działaniu programu).
- **`inline`** przy zmiennej w nagłówku: wolno ją zdefiniować w wielu plikach, a w programie i tak będzie
  jedna.
- **`1U << 1`**: przesunięcie bitowe, czyli liczba z ustawionym bitem nr 1 (= 2). Flagi to pojedyncze bity,
  więc w jednym bajcie mieści się ich osiem; sprawdza się je przez `(flags & kFlagSnapshot) != 0`.

```cpp
struct BookUpdate {
  Seq seq = 0;
  std::int64_t ts_us = 0;
  Price price = 0;
  std::uint32_t qty = 0;
  Side side = Side::Bid;
  std::uint8_t flags = 0;
  std::uint16_t reserved = 0;
  friend bool operator==(const BookUpdate&, const BookUpdate&) = default;
};
static_assert(sizeof(BookUpdate) == 32, "two records per 64-byte cache line");
static_assert(std::is_trivially_copyable_v<BookUpdate>);
```

- **`struct`**: zestaw pól pod jedną nazwą (w C++ to prawie to samo co `class`, tylko pola są domyślnie
  publiczne). `= 0` przy polu to wartość domyślna.
- **`operator== ... = default`**: kompilator sam pisze porównanie „wszystkie pola równe”. **`friend`**
  pozwala tej funkcji widzieć pola struktury, choć nie jest jej metodą.
- **`static_assert`**: warunek sprawdzany podczas kompilacji; jeśli nie jest spełniony, kod się nie
  skompiluje. Tu pilnuje, że rekord ma dokładnie 32 bajty, bo od tego zależy format pliku i pakietów.
- **`sizeof`**: rozmiar typu w bajtach. Kolejność pól jest dobrana tak, żeby nie było „dziur” (paddingu):
  3 x 8 + 4 + 1 + 1 + 2 = 32.
- **Linia cache (cache line)**: procesor czyta pamięć blokami po 64 bajty, więc w jednym bloku mieszczą się
  dokładnie dwa rekordy.
- **`std::is_trivially_copyable_v`**: sprawdzenie, że strukturę można skopiować bajt po bajcie (bez
  konstruktorów, wskaźników itp.), czyli że wolno ją zapisać do pliku i wysłać przez sieć jako bajty.

**Endianness (kolejność bajtów).** Liczba wielobajtowa może być zapisana od najmłodszego bajtu
(little-endian, jak na x86 i ARM) albo od najstarszego (big-endian). `static_assert(std::endian::native ==
std::endian::little)` gwarantuje, że kod nie skompiluje się na maszynie, na której format by się popsuł.

**Plik dnia** to `FileHeader` (64 bajty: „magiczne” bajty `MDFBOOK1` do rozpoznania pliku, wersja, liczba
rekordów, rozmiar ticka i lota, symbol), a po nim rekordy jeden za drugim. **`std::array<char, 8>`** to
tablica o stałym rozmiarze znanym w czasie kompilacji (bezpieczniejsza wersja `char[8]`).

**Pakiet UDP** to `PacketHeader` (16 bajtów: magic, liczba aktualizacji, flagi, numer pierwszej
aktualizacji) i do 45 rekordów. Dlaczego 45:

```cpp
inline constexpr std::size_t kMaxPacketBytes = 1472;
inline constexpr std::size_t kMaxUpdatesPerPacket =
    (kMaxPacketBytes - sizeof(PacketHeader)) / sizeof(BookUpdate);  // 45
```

Ramka Ethernet ma 1500 bajtów (**MTU**, największa paczka, jaką sieć przesyła w całości); 20 bajtów zajmuje
nagłówek IPv4, 8 nagłówek UDP, zostaje 1472. Większy datagram zostałby pocięty na **fragmenty IP**, a
zgubienie jednego fragmentu gubi cały datagram. Pakiet z liczbą aktualizacji 0 to **heartbeat** („żyję,
następna aktualizacja będzie miała numer X”).

```cpp
std::size_t encode_packet(std::span<std::byte> out, Seq first_seq, std::uint16_t flags,
                          std::span<const BookUpdate> updates) noexcept;
std::optional<PacketView> decode_packet(std::span<const std::byte> in) noexcept;
```

- **`std::span<T>`**: „widok” na ciągły fragment pamięci (wskaźnik + długość), bez kopiowania i bez
  posiadania tej pamięci. Można do niego podać tablicę, wektor albo kawałek bufora.
- **`std::byte`**: typ „surowy bajt”, bez znaczenia liczbowego.
- **`noexcept`**: obietnica, że funkcja nie rzuca wyjątków (kompilator może wtedy generować prostszy kod).
- **`std::optional<T>`**: „może jest wartość, a może nie”. `decode_packet` zwraca pusty `optional`
  (`std::nullopt`), gdy pakiet jest zepsuty.

`decode_packet` (w `src/message.cpp`) nie ufa sieci: sprawdza magic, czy długość zgadza się dokładnie z
liczbą aktualizacji, czy numery są kolejne i czy strona to 0 albo 1. Dopiero wtedy zwraca widok.

```cpp
template <class T>
[[nodiscard]] T load(std::span<const std::byte> in) noexcept {
  T value;
  std::memcpy(&value, in.data(), sizeof(T));
  return value;
}
```

- **`template <class T>`**: szablon, czyli funkcja napisana raz dla dowolnego typu `T`; kompilator tworzy
  osobną wersję dla każdego użytego typu (`load<PacketHeader>`, `load<BookUpdate>`).
- **`[[nodiscard]]`**: kompilator ostrzeże, jeśli ktoś wywoła funkcję i zignoruje wynik.
- **`std::memcpy`**: kopiuje bajty z jednego miejsca w drugie. To poprawny sposób na odczytanie struktury z
  bufora bajtów. Rzutowanie wskaźnika (`reinterpret_cast<const PacketHeader*>(buf)`) wygląda prościej, ale
  łamie reguły C++ (tzw. strict aliasing) i jest **niezdefiniowanym zachowaniem** (UB): kompilator może wtedy
  wygenerować cokolwiek. `memcpy` o stałym rozmiarze kompilator i tak zamienia na jedną instrukcję.

**Snapshot przez TCP**: klient wysyła 8-bajtowe `SnapshotRequest`, serwer odpowiada `SnapshotHeader` (numer
`seq`, do którego księga sięga, flagi stanu księgi, liczba poziomów) i listą `WireLevel` (cena, wielkość),
od najlepszego poziomu.

## 3. Czytanie pliku: `include/mdfeed/day_file.hpp`, `src/day_file.cpp`

```cpp
struct FileCloser {
  void operator()(std::FILE* f) const noexcept { std::fclose(f); }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;
```

- **RAII** (Resource Acquisition Is Initialization): zasób (plik, gniazdo, pamięć) należy do obiektu i
  jest zwalniany w jego **destruktorze**, czyli funkcji wywoływanej automatycznie, gdy obiekt przestaje
  istnieć. Nie da się więc zapomnieć zamknąć pliku, nawet gdy po drodze poleci wyjątek.
- **`std::unique_ptr<T, D>`**: inteligentny wskaźnik, jedyny właściciel obiektu; gdy znika, wywołuje
  „usuwacz” `D`. Tu usuwaczem jest `FileCloser`, który robi `fclose`.
- **`operator()`**: dzięki niemu obiekt można „wywołać” jak funkcję (`closer(f)`).

`DayFileReader` w konstruktorze otwiera plik, czyta nagłówek i sprawdza magic, wersję i rozmiar rekordu, a
także czy długość pliku zgadza się z liczbą rekordów (inaczej plik został ucięty). Błąd zgłasza
**wyjątkiem** (`throw std::runtime_error(...)`): obiekt, którego nie dało się poprawnie zbudować, po prostu
nie powstaje. `read(std::span<BookUpdate> out)` wczytuje do podanego bufora tyle rekordów, ile się zmieści,
jednym `fread`. `rewind()` wraca na początek (benchmark robi 5 przebiegów).

## 4. Order book: `include/mdfeed/order_book.hpp`, `src/order_book.cpp`

Najpierw całość w dwóch zdaniach: każda strona księgi (`BookSide`) to tablica, w której indeks to cena w
tickach, a wartość to wielkość na tej cenie, plus mapa bitowa „który poziom jest niepusty”. `OrderBook` to
dwie takie strony i zasady giełdy (snapshoty), a do tego zapis, odczyt i hash całej księgi.

### 4.1 Pola `BookSide`

```cpp
class BookSide {
 public:
  BookSide(Side side, std::size_t window_ticks, std::size_t far_capacity);
  void set(Price price, Qty qty) noexcept;
  [[nodiscard]] std::optional<Level> best() const noexcept;
  ...
 private:
  Side side_;
  std::size_t window_;          // number of prices covered by the arrays (power of two)
  std::size_t margin_;          // re-center when the best price gets this close to an edge
  Price base_ = 0;              // price of qty_[0]
  bool placed_ = false;
  std::int64_t best_ = kNone;   // index of the best non-empty level inside the window
  std::size_t count_ = 0;
  std::vector<Qty> qty_;              // qty_[i] = size at price base_ + i (0 = empty)
  std::vector<std::uint64_t> bits_;   // bit i set <=> qty_[i] != 0
  std::vector<Level> far_;            // levels outside the window, sorted by price
  std::vector<Level> scratch_;        // only used by recenter()
};
```

- **`class`** z sekcjami **`public`** (dostępne dla wszystkich) i **`private`** (tylko dla metod klasy).
  Podkreślnik na końcu nazwy (`qty_`) to konwencja Google: „pole klasy”.
- **Metoda `const`** (`best() const`): obiecuje, że nie zmienia obiektu; można ją wywołać na stałej
  referencji.
- **`std::vector<T>`**: tablica o zmiennym rozmiarze, która sama zarządza swoją pamięcią (RAII). Elementy
  leżą w pamięci jeden za drugim, co jest bardzo szybkie dla procesora.
- **`std::size_t`**: typ bez znaku na rozmiary i indeksy.

Dlaczego okno, a nie tablica na wszystkie ceny: ceny w danych sięgają od 556,8 do 4,5 mln USDT, czyli 45 mln
ticków. Tablica 2^21 ticków (ok. 210 tys. USDT) wokół pierwszej ceny mieści wszystkie aktualizacje dnia
poza 273. Te nieliczne trafiają do małego posortowanego wektora `far_`. Szczegóły i liczby: `docs/DESIGN.md`.

### 4.2 Konstruktor

```cpp
BookSide::BookSide(Side side, std::size_t window_ticks, std::size_t far_capacity)
    : side_(side), window_(window_ticks), margin_(window_ticks / 8),
      qty_(window_ticks, 0), bits_(window_ticks / 64, 0) {
  if (window_ticks < 64 || !std::has_single_bit(window_ticks)) {
    throw std::invalid_argument("window_ticks must be a power of two >= 64");
  }
  far_.reserve(far_capacity);
}
```

- **Lista inicjalizacyjna** (po dwukropku): pola są tworzone od razu z podanymi wartościami, zanim wykona
  się ciało konstruktora. `qty_(window_ticks, 0)` tworzy wektor 2^21 zer.
- **`std::has_single_bit`**: czy liczba jest potęgą dwójki.
- **`reserve`**: rezerwuje pamięć na tyle elementów z góry, żeby późniejsze dodawanie jej nie alokowało.

To tutaj dzieje się **cała alokacja pamięci** księgi. Później żadna operacja jej nie przydziela; to jest
„zero alokacji w gorącej pętli” (gorąca pętla = kod wykonywany dla każdej z 79 mln aktualizacji).
Alokacja (`new`/`malloc`) kosztuje dziesiątki lub setki nanosekund, a czasem znacznie więcej, czyli więcej
niż cała aktualizacja (4 ns).

### 4.3 `set`: jedna aktualizacja

```cpp
void BookSide::set(Price price, Qty qty) noexcept {
  if (!placed_) {
    if (qty == 0) return;
    place_window(price);
  }
  if (store(price, qty)) {
    maybe_recenter();
  }
}
```

Przy pierwszej cenie okno ustawia się tak, żeby ta cena była w środku (`place_window`). Potem `store`
zapisuje wielkość i zwraca `true`, jeśli najlepsza cena mogła się zmienić; tylko wtedy sprawdzamy, czy nie
trzeba przesunąć okna.

```cpp
bool BookSide::store(Price price, Qty qty) noexcept {
  const Price i = price - base_;
  if (i >= 0 && i < static_cast<Price>(window_)) {
    return store_in_window(static_cast<std::size_t>(i), qty);
  }
  store_far(price, qty);
  return true;
}
```

- **`static_cast<T>(x)`**: jawna, bezpieczna zamiana typu (tu między liczbą ze znakiem i bez). Kompilator z
  `-Wall -Wextra` ostrzega przy niejawnych zamianach, więc w kodzie są jawne.

```cpp
bool BookSide::store_in_window(std::size_t i, Qty qty) noexcept {
  Qty& slot = qty_[i];
  const bool was_set = slot != 0;
  slot = qty;
  const std::uint64_t bit = std::uint64_t{1} << (i % 64);
  ...
  if (qty != 0) {
    if (was_set) return false;           // only the size changed
    bits_[i / 64] |= bit;                // the level appears
    ++count_;
    if (better(index, best_)) { best_ = index; return true; }
    return false;
  }
  if (!was_set) return false;            // removing a level that was not there
  bits_[i / 64] &= ~bit;                 // the level disappears
  --count_;
  if (index != best_) return false;
  best_ = is_bid() ? occupied_below(i) : occupied_above(i);
  return true;
}
```

- **Referencja `Qty& slot`**: druga nazwa dla tego samego miejsca w pamięci (tu: komórki `qty_[i]`).
  Zapis do `slot` zmienia `qty_[i]`. W przeciwieństwie do wskaźnika referencja nie może być pusta.
- **`|=` i `&= ~bit`**: ustawienie i wyzerowanie jednego bitu w słowie 64-bitowym.

Cztery przypadki: zmiana wielkości istniejącego poziomu (nic więcej), nowy poziom (bit na 1, może być nowym
najlepszym), usunięcie poziomu (bit na 0) i usunięcie **najlepszego** poziomu, jedyny wymagający szukania.

### 4.4 Szukanie następnego poziomu w mapie bitowej

```cpp
std::int64_t BookSide::occupied_below(std::size_t i) const noexcept {
  std::size_t w = i / 64;
  std::uint64_t bits = bits_[w] & ((std::uint64_t{1} << (i % 64)) - 1);  // bits below i only
  while (bits == 0) {
    if (w == 0) return kNone;
    bits = bits_[--w];
  }
  return static_cast<std::int64_t>(w * 64 + 63 - std::countl_zero(bits));
}
```

Po usunięciu najlepszego bidu szukamy najbliższego niepustego poziomu poniżej. Zamiast sprawdzać ceny po
jednej, patrzymy na całe 64-bitowe słowa mapy: maska `(1 << b) - 1` zostawia tylko bity poniżej pozycji `b`,
puste słowa przeskakujemy po 64 ceny naraz, a **`std::countl_zero`** (liczba zer od lewej, jedna instrukcja
procesora) mówi, gdzie w słowie jest najwyższy ustawiony bit. `occupied_above` robi to samo w górę dla asków
(z `std::countr_zero`), z jednym haczykiem: przesunięcie 64-bitowej liczby o 64 bity to UB, stąd osobny
przypadek `b == 63`.

### 4.5 Przesuwanie okna, `best`, `for_each`

- `maybe_recenter`: jeśli najlepsza cena jest bliżej niż 1/8 okna od brzegu (albo jest poza oknem),
  `recenter` kopiuje wszystkie poziomy do `scratch_`, czyści stronę, ustawia okno na nowo i zapisuje poziomy
  z powrotem. Rzadkie (w tym dniu: 0 razy), w testach wymuszane małymi oknami.
- `best()` zwraca `std::optional<Level>`: pusty, gdy strona nie ma poziomów. Najlepszy może być w oknie
  (`best_`) albo w `far_` (np. bid powyżej okna).
- `for_each(f)` przechodzi poziomy od najlepszego na zewnątrz i woła `f` dla każdego, dopóki `f` zwraca
  `true`. To **szablon w nagłówku**: kod szablonu musi być widoczny tam, gdzie się go używa, więc nie może
  siedzieć w `.cpp`. `F&& f` to **referencja przekazująca** (forwarding reference): przyjmuje dowolną
  funkcję albo **lambdę** bez kopiowania.
- **Lambda** to funkcja zapisana w miejscu użycia, np. `[&](const Level& level) { out[n++] = level; return
  n < out.size(); }`; `[&]` znaczy, że lambda widzi zmienne z otoczenia przez referencję.
- `top(out)` używa `for_each`, żeby skopiować `out.size()` najlepszych poziomów.
- `clear()` zeruje tylko niepuste poziomy (idzie po ustawionych bitach), a nie 2 mln komórek.

### 4.6 `OrderBook::apply`: zasady giełdy

```cpp
void OrderBook::apply(const BookUpdate& u) noexcept {
  if ((u.flags & kFlagSnapshot) != 0) {
    if (!in_snapshot_) {  // first row of a new exchange snapshot: start from an empty book
      clear();
      in_snapshot_ = true;
      started_ = true;
    }
  } else {
    in_snapshot_ = false;
    if (!started_) { ++skipped_; return; }
  }
  mutable_side(u.side).set(u.price, static_cast<Qty>(u.qty));
}
```

- **`const BookUpdate& u`**: przekazanie przez **stałą referencję**: bez kopiowania 32 bajtów i z
  gwarancją, że funkcja nie zmieni oryginału.

Pierwszy wiersz snapshotu giełdy po zwykłych aktualizacjach czyści księgę (giełda przysłała księgę od nowa),
kolejne ją wypełniają. Zwykłe aktualizacje przed pierwszym snapshotem są pomijane, bo nie znamy reszty
księgi. Te dwa bity stanu (`started_`, `in_snapshot_`) są częścią księgi: trafiają do hasha i do snapshotu
z serwera, bo bez nich handler po wczytaniu snapshotu zrobionego w środku snapshotu giełdy źle potraktowałby
kolejny wiersz (test `SnapshotTakenInsideAnExchangeSnapshotContinuesIt`).

### 4.7 Zapis, odczyt, hash, porównanie

- `save(BookSnapshot&)` kopiuje wszystkie poziomy do dwóch wektorów (od najlepszego) i flagi stanu;
  `load(const BookSnapshot&)` robi odwrotnie. Wektory w `BookSnapshot` są czyszczone przez `clear()`, który
  zachowuje pojemność, więc kolejne zapisy już nie alokują.
- `hash()` miesza ceny i wielkości wszystkich poziomów funkcją **splitmix64** (kilka mnożeń i przesunięć,
  po których mała zmiana wejścia zmienia cały wynik). Dwie księgi o tym samym hashu są (z ogromnym
  prawdopodobieństwem) identyczne. Handler zapisuje hash w **checkpointach**, a `replay_bench` sprawdza go
  na tych samych numerach.
- `operator==` porównuje liczbę poziomów i to, czy każdy poziom jednej księgi ma tę samą wielkość w drugiej.
  Położenie okna nie ma znaczenia.

## 5. Liczenie alokacji: `src/alloc_counter.cpp`

```cpp
void* operator new(std::size_t size) {
  if (void* p = counted_malloc(size)) return p;
  throw std::bad_alloc();
}
```

W C++ można podmienić globalny **`operator new`** (funkcję, która przydziela pamięć dla każdego `new`, a więc
też dla `std::vector`). Ta wersja zwiększa licznik i woła `malloc`. Licznik to **`std::atomic`**, czyli
zmienna, którą wiele wątków może bezpiecznie zwiększać jednocześnie. Ten plik jest dołączany tylko do testów
i benchmarku (osobny cel CMake `mdfeed_alloc_counter`), nie do biblioteki. Dzięki niemu test
`NoHeapAllocationWhileApplyingUpdates` i benchmark mogą powiedzieć: 0 alokacji.

## 6. Pomiar czasu: `include/mdfeed/stats.hpp`

- `now_ns()` czyta **`std::chrono::steady_clock`**, zegar monotoniczny: nigdy nie cofa się (w
  przeciwieństwie do zegara ściennego, który może przestawić np. synchronizacja czasu).
- `LatencyHistogram` ma jeden licznik na każdą nanosekundę do zadanego maksimum i jeden „przepełnienia”.
  `record` to jedno zwiększenie licznika, bez alokacji, więc można go wołać w mierzonej pętli.
- `percentile(p)`: **percentyl metodą najbliższej rangi**: najmniejsza wartość v, dla której co najmniej p%
  pomiarów jest ≤ v. p99 = 42 ns znaczy: 99% aktualizacji trwało najwyżej 42 ns.
- `measure_clock()` mierzy rozdzielczość zegara. Na Apple Silicon zegar tyka co 41,7 ns (24 MHz), czyli
  dłużej niż przeciętna aktualizacja (4 ns). Dlatego pojedyncza aktualizacja ma czas „0” albo „42 ns” i
  dlatego mierzymy też całe eventy.

## 7. Benchmark bez sieci: `apps/replay_bench.cpp`

`main` parsuje argumenty (`cli::Args` w `apps/cli.hpp`: pary `--nazwa wartość`), otwiera plik i wybiera tryb:

- `throughput`: 5 przebiegów; w każdym nowa księga, plik czytany kawałkami po 4 mln rekordów. Czas mierzony
  tylko wokół pętli z `book.apply(u)`, a czytanie pliku osobno. Po każdym evencie (flaga końca eventu)
  czytamy najlepszy bid i ask, a z `--top 3` kopiujemy po 3 najlepsze poziomy na stronę. Liczy też
  alokacje w pętli (`allocation_count()` przed i po).
- `update-latency`: zegar przed i po każdym `apply` (wynik do histogramu).
- `event-latency`: zegar na granicach eventów.
- `dump`: wypisuje księgę po każdym evencie (dla `validate.py`).
- `verify`: odtwarza dzień i porównuje hash księgi z checkpointami handlera.

Wynik każdego trybu to JSON (`cli::Json`), wypisany na ekran i zapisany przez `--json`. `std::cerr` to
strumień błędów (komunikaty dla człowieka), a `std::cout` zwykłe wyjście (wynik).

## 8. Maszyna stanów: `include/mdfeed/feed_handler.hpp`, `src/feed_handler.cpp`

W skrócie: `FeedHandler` dostaje kolejne aktualizacje, heartbeaty i snapshoty i odpowiada „poproś o
snapshot” albo „wszystko w porządku”. Nie ma w nim żadnej sieci, dlatego da się go testować zwykłymi
wywołaniami funkcji.

```cpp
enum class FeedState : std::uint8_t { Synced, GapDetected, Recovering };
```

```cpp
bool FeedHandler::on_message(const BookUpdate& u) noexcept {
  ++stats_.messages_received;
  if (u.seq <= last_seq_) { ++stats_.duplicates; return false; }   // already have it
  if (state_ != FeedState::Synced) { buffer(u); return false; }    // keep it for later
  if (u.seq == last_seq_ + 1) {                                    // the normal case
    book_.apply(u);
    last_seq_ = u.seq;
    ++stats_.messages_applied;
    return false;
  }
  ++stats_.gaps;                                                   // seq > expected: a gap
  stats_.missing_at_detection += u.seq - last_seq_ - 1;
  state_ = FeedState::GapDetected;
  buffer(u);
  return true;                                                     // caller: ask for a snapshot
}
```

Kolejno: duplikat (numer, który już mamy) ignorujemy; jeśli trwa odzyskiwanie, odkładamy wiadomość do
bufora; jeśli to dokładnie następny numer, stosujemy go do księgi; w przeciwnym razie mamy **lukę**.

```cpp
bool FeedHandler::on_snapshot(const BookSnapshot& snapshot) noexcept {
  if (state_ == FeedState::Synced) return false;
  if (snapshot.seq < last_seq_) { ...; state_ = FeedState::GapDetected; return true; }  // too old
  book_.load(snapshot);
  last_seq_ = snapshot.seq;
  std::size_t i = 0;
  for (; i < buffer_.size(); ++i) {
    const BookUpdate& u = buffer_[i];
    if (u.seq <= last_seq_) continue;        // already inside the snapshot
    if (u.seq != last_seq_ + 1) break;       // a hole: not enough
    book_.apply(u);
    last_seq_ = u.seq;
  }
  if (i == buffer_.size()) { buffer_.clear(); state_ = FeedState::Synced; return false; }
  buffer_.erase(buffer_.begin(), buffer_.begin() + i);   // drop what was used, ask again
  state_ = FeedState::GapDetected;
  return true;
}
```

Snapshot z numerem S to księga po wszystkich wiadomościach do S włącznie. Wczytujemy go, pomijamy z bufora
to, co snapshot już zawiera, i stosujemy resztę, dopóki numery są kolejne. Jeśli doszliśmy do końca bufora,
jesteśmy znowu SYNCED. Jeśli trafiliśmy na dziurę (zgubiona paczka w trakcie odzyskiwania albo snapshot
starszy od zgubionej wiadomości), prosimy o kolejny snapshot.

- **Heartbeat** (`on_heartbeat`): „następna będzie miała numer X”. Jeśli X > ostatni + 1, zgubiliśmy
  końcówkę, a żadna późniejsza wiadomość by tego nie pokazała.
- **Bufor** ma pojemność zarezerwowaną z góry (1 mln wiadomości). Gdy się zapełni, jest opróżniany: następny
  snapshot i tak będzie nowszy.

## 9. Gniazda sieciowe: `include/mdfeed/net.hpp`, `src/net.cpp`

**Gniazdo (socket)** to „końcówka” połączenia sieciowego; system operacyjny daje do niego numer (**file
descriptor**, deskryptor), którym potem się posługujemy.

```cpp
class Socket {
 public:
  explicit Socket(int fd) noexcept : fd_(fd) {}
  ~Socket() { reset(); }
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  ...
};
```

- **Destruktor `~Socket()`** zamyka deskryptor: RAII dla gniazd.
- **`= delete`** przy kopiowaniu: obiektu nie da się skopiować, bo dwie kopie zamknęłyby ten sam deskryptor
  (a drugi `close` mógłby zamknąć coś zupełnie innego, co dostało ten numer w międzyczasie).
- **Konstruktor przenoszący `Socket(Socket&&)`**: zamiast kopii można gniazdo **przenieść** (move): nowy
  obiekt przejmuje deskryptor, a stary dostaje -1 i niczego nie zamknie. `Socket&&` to referencja do obiektu
  tymczasowego / przenoszonego, a **`std::exchange(a, b)`** zwraca stare `a` i wpisuje do niego `b`.
- **`explicit`**: konstruktora nie da się użyć do niejawnej zamiany `int` na `Socket`.

Najważniejsze wywołania systemowe:

| Wywołanie | Co robi |
|-----------|---------|
| `socket(AF_INET, SOCK_DGRAM / SOCK_STREAM, 0)` | tworzy gniazdo IPv4, UDP albo TCP |
| `bind(adres, port)` | przypina gniazdo do lokalnego adresu i **portu** (numeru, po którym system wie, do którego programu oddać dane) |
| `listen` / `accept` | serwer TCP: czeka na połączenia / przyjmuje jedno, dostając nowe gniazdo dla tego klienta |
| `connect` | klient TCP: nawiązuje połączenie (**handshake** w 3 krokach: SYN, SYN-ACK, ACK); dla UDP tylko ustala domyślnego odbiorcę |
| `send` / `recv` | wysyła / odbiera bajty |
| `poll` | czeka, aż któreś z kilku gniazd będzie gotowe do czytania, z limitem czasu |
| `setsockopt` | ustawia opcję gniazda |

**UDP a TCP.** UDP wysyła pojedyncze **datagramy**: bez połączenia, bez potwierdzeń, mogą zginąć albo przyjść
w innej kolejności, ale nikt na nic nie czeka. TCP to strumień bajtów z gwarancją dostarczenia i kolejności
(zgubione kawałki są wysyłane ponownie), kosztem czekania. Stąd podział: aktualizacje przez UDP, snapshot
przez TCP.

**Multicast** to UDP wysyłane na adres grupy (tu `239.255.0.1`, zakres 239.x to adresy „lokalne”
organizacji); dostaje go każdy, kto do grupy dołączył, a nadawca wysyła raz, niezależnie od liczby
odbiorców. Ustawienia w `udp_sender`:

- `IP_MULTICAST_IF` = 127.0.0.1: wysyłaj przez interfejs pętli zwrotnej (**loopback**, `lo0` na Macu:
  wirtualna sieć wewnątrz komputera). Bez tego macOS wybiera interfejs domyślnej trasy (Wi-Fi).
- `IP_MULTICAST_LOOP` = 1: dostarczaj też odbiorcom na tym samym komputerze.
- `IP_MULTICAST_TTL` = 1: **TTL** (time to live) to licznik, który każdy router zmniejsza o 1; przy 1 pakiet
  nie opuści lokalnej sieci.

W `udp_receiver`: `SO_REUSEADDR` / `SO_REUSEPORT` pozwalają kilku programom słuchać na tym samym porcie;
`SO_RCVBUF` prosi o duży bufor odbiorczy w jądrze systemu (system może dać mniej: w maszynie wirtualnej,
na której powstały wyniki, dał 416 KB z 8 MB);
`IP_ADD_MEMBERSHIP` dołącza do grupy na interfejsie 127.0.0.1.

Pozostałe drobiazgi:

- **`htons(port)`**: zamienia liczbę na **kolejność sieciową** (big-endian), w której protokoły IP zapisują
  porty i adresy.
- **`TCP_NODELAY`**: wyłącza **algorytm Nagle'a**, który wstrzymuje małe paczki, żeby skleić je w większe;
  dla krótkich zapytań to niepotrzebne opóźnienie.
- **Gniazdo nieblokujące** (`O_NONBLOCK`, `MSG_DONTWAIT`): `recv` nie czeka na dane, tylko od razu zwraca
  „nic nie ma” (`EAGAIN`). Dzięki temu jedna pętla obsługuje kilka gniazd.
- **`errno`**: kod błędu ostatniego wywołania systemowego. Każdy błąd jest zamieniany na wyjątek
  `std::system_error` z opisem.
- **`SIGPIPE`**: zapis do zamkniętego połączenia TCP domyślnie zabija proces sygnałem;
  `ignore_sigpipe()` zamienia to w zwykły błąd.
- `send_datagram` ponawia wysyłkę przy `ENOBUFS` (macOS: pełna kolejka wysyłania) i przy `ECONNREFUSED`
  (unicast: odbiorca już nie słucha, co dla UDP nie jest błędem).

## 10. Nadawca: `apps/publisher.cpp`

Całość: czyta plik kawałkami, pakuje aktualizacje po 45 w pakiet, każdy pakiet wysyła najpierw przez TCP do
snapshot servera (ten nie może niczego zgubić), potem przez UDP do subskrybentów, z ewentualnym celowym
gubieniem.

```cpp
const auto flush = [&] {
  if (batch_size == 0) return;
  const std::size_t bytes =
      encode_packet(packet, batch[0].seq, 0, std::span(batch.data(), batch_size));
  if (ingest.valid()) net::send_all(ingest, std::span<const std::byte>(packet.data(), bytes));
  send_packet(bytes, true);   // may be dropped on purpose
  batch_size = 0;
};
```

- `flush` to lambda; `[&]` daje jej dostęp do zmiennych funkcji (`batch`, `packet`, gniazd).
- `send_packet` losuje (`std::bernoulli_distribution(drop_rate)`, czyli „tak” z prawdopodobieństwem
  `drop_rate`), czy pakiet „zginie”. Generator **`std::mt19937_64`** z ziarnem `--seed` daje powtarzalne
  losowania.
- **Tempo**: dla każdej aktualizacji liczymy, kiedy powinna wyjść (`--rate`: n / rate sekund od startu,
  `--speed`: czas giełdy). Jeśli jesteśmy przed czasem o więcej niż 50 µs, wysyłamy to, co już jest w
  pakiecie, i śpimy; podczas dłuższej przerwy co 100 ms idzie heartbeat.
- Na końcu 5 razy heartbeat „koniec sesji” (5 razy, bo UDP może go zgubić) i podsumowanie w JSON.

## 11. Serwer snapshotów: `apps/snapshot_server.cpp`

Jeden wątek i jedna pętla `poll()` nad: gniazdem nasłuchującym publishera, gniazdem nasłuchującym klientów,
połączeniem z publisherem i połączeniami klientów. Jeden wątek oznacza brak blokad (**mutexów**) i brak
wyścigów danych.

```cpp
while (have_ - used >= sizeof(PacketHeader)) {
  const auto header = load<PacketHeader>(std::span(in_).subspan(used));
  const std::size_t size = sizeof(PacketHeader) + header.count * sizeof(BookUpdate);
  if (have_ - used < size) break;  // the rest of this packet has not arrived yet
  ... decode_packet, apply every update ...
  used += size;
}
std::memmove(in_.data(), in_.data() + used, have_ - used);  // keep the partial packet
```

TCP to strumień bajtów, nie pakietów: jedno `recv` może zwrócić półtora pakietu. `drain_ingest` dokleja
bajty do bufora `in_`, przetwarza wszystkie kompletne pakiety, a niekompletną resztę przesuwa na początek
(`memmove`, bo obszary mogą na siebie zachodzić). To się nazywa **ramkowanie** (framing) strumienia.

`serve(k)`: odbiera 8-bajtowe zapytanie, najpierw dociąga wszystko od publishera (żeby snapshot był jak
najświeższy), robi `book_.save(snapshot_)`, skleja nagłówek i poziomy w jeden bufor i wysyła `send_all`.
Ctrl-C (sygnał **SIGINT**) ustawia flagę `g_stop` typu `volatile std::sig_atomic_t` (jedyny typ, który wolno
bezpiecznie zmieniać w obsłudze sygnału); pętla się kończy i serwer wypisuje podsumowanie.

## 12. Odbiorca: `apps/handler.cpp`

Pętla główna, w czterech krokach:

1. **Czytaj**: do 64 pakietów UDP naraz (nieblokująco). Każdy sprawdza `decode_packet`. Heartbeat idzie do
   `feed.on_heartbeat`, aktualizacje po kolei do `feed.on_message`. Zapamiętujemy w mapie bitowej
   `received`, które numery w ogóle dotarły (do statystyki strat na końcu).
2. **Odzyskuj**: jeśli `FeedHandler` poprosił o snapshot, `SnapshotClient::fetch` wysyła zapytanie przez
   TCP (jedno trwałe połączenie), czyta nagłówek i poziomy (`recv_all`, który czyta dokładnie tyle bajtów,
   ile trzeba) i oddaje snapshot do `feed.on_snapshot`. Po udanym odzyskaniu: pomiar czasu i checkpoint.
3. **Koniec?** Jeśli był heartbeat „koniec sesji” i jesteśmy zsynchronizowani do ostatniego numeru, kończymy.
4. **Czekaj**: jeśli nic nie przyszło, `poll` do 100 ms (1 ms, gdy czekamy na snapshot); po 10 s ciszy koniec.

Checkpointy (`apps/checkpoint.hpp`): para (numer, hash księgi) po każdym odzyskaniu, co 1 mln aktualizacji i
na końcu, zapisywana do pliku binarnego. `replay_bench --mode verify` sprawdza je bez sieci.

## 13. Testy: `tests/`

**GoogleTest**: `TEST(Grupa, Nazwa) { ... }` to jeden test; `EXPECT_EQ(a, b)` zgłasza błąd i idzie dalej,
`ASSERT_EQ` zgłasza błąd i przerywa test. `TEST_F` używa wspólnego przygotowania (**fixture**, klasa z
`SetUp`), a `TEST_P` z `INSTANTIATE_TEST_SUITE_P` uruchamia ten sam test dla wielu parametrów.

- `test_message.cpp`: pakiet zapisany ręcznie bajt po bajcie dekoduje się poprawnie; kodowanie i
  dekodowanie w obie strony; każdy rodzaj zepsutego pakietu jest odrzucany; zapis i odczyt pliku dnia.
- `test_order_book.cpp`: dodanie, zmiana, usunięcie poziomu; przypadki brzegowe mapy bitowej (bity 0 i 63
  słowa); poziomy poza oknem i przesuwanie okna; zasady snapshotów; zapis/odczyt/hash; zero alokacji; główny
  test **`OrderBookVsReference`**: losowe aktualizacje porównywane po każdej z prostą księgą na `std::map`
  (drzewo posortowane, wolne, ale oczywiście poprawne), dla okien od 64 ticków do 2^21.
- `test_feed_handler.cpp`: każdy przypadek maszyny stanów osobno, a na koniec **`RandomLoss`**: losowe
  gubienie od 0% do 50% paczek i serwer snapshotów opóźniony o losową liczbę wiadomości; po każdym
  odzyskaniu księga musi być identyczna z odbudowaną od zera.
- `tools/test_tools.py` (pytest): układ bajtów w Pythonie zgadza się z C++, konwersja daje z powrotem te same
  rekordy przy każdym podziale na kawałki, cena spoza siatki ticków jest odrzucana.

## 14. Budowanie: `CMakeLists.txt`, `CMakePresets.json`

- **CMake** generuje pliki budowania (np. Makefile) z opisu projektu. `add_library(mdfeed ...)` to biblioteka,
  `add_executable` program, `target_link_libraries` mówi, co z czym połączyć.
- Flagi ostrzeżeń `-Wall -Wextra -Wpedantic -Wshadow` (a w skrypcie także `-Werror`: ostrzeżenie = błąd)
  dotyczą tylko naszego kodu (cel `mdfeed_warnings`).
- Presety: `debug` (`-O0 -g` + sanitizery), `release` (`-O3`), `asan` (`-O2 -g` + sanitizery).
  **AddressSanitizer** wykrywa błędy pamięci (wyjście poza tablicę, użycie zwolnionej pamięci),
  **UndefinedBehaviorSanitizer** niezdefiniowane zachowanie (np. przepełnienie liczby ze znakiem, złe
  przesunięcie bitowe).
- **FetchContent** pobiera GoogleTest podczas konfiguracji (sprawdzając jego hash SHA-256).
- `CMAKE_EXPORT_COMPILE_COMMANDS` zapisuje `compile_commands.json`, z którego korzysta **clangd** w VS Code
  (podpowiedzi i błędy na bieżąco).

## 15. Narzędzia w Pythonie i skrypty

- `tools/validate.py`: uruchamia `replay_bench --mode dump` i porównuje księgę z C++ z trzema źródłami:
  wynikiem projektu lob (top 3 po każdym evencie), snapshotami Tardisa (top 25 co setny, top 3 każdy) i
  kwotowaniami Tardisa (najlepszy bid/ask). Wszystko jako liczby całkowite ticków i lotów.
- `tools/bench_python.py`: niezmieniony kernel Numby z projektu lob (`tools/lob_ladder.py`) na tym samym
  pliku i z tą samą pracą, mierzony tak samo jak C++.
- `tools/book_stats.py`: fakty o danych, które uzasadniają strukturę księgi (`docs/DESIGN.md`).
- `tools/report.py`: drukuje tabele z README z plików w `results/`.
- `scripts/run.sh KROK`: każdy krok projektu jedną komendą; `scripts/network.sh`: jeden przebieg sieciowy
  (serwer, handler, publisher, potem sprawdzenie checkpointów).

## 16. Rzeczy z C++ do powtórzenia

Od najważniejszych dla tego projektu:

1. **RAII i destruktory**: dlaczego `Socket`, `FilePtr` i `std::vector` nigdy nie „wyciekają”, także przy
   wyjątku.
2. **Semantyka przenoszenia (move)**: `T&&`, konstruktor przenoszący, `std::move`, `std::exchange`; dlaczego
   `Socket` ma usunięte kopiowanie.
3. **Referencje i `const`**: `T&`, `const T&`, metody `const`; kiedy przekazywać przez wartość, a kiedy przez
   referencję.
4. **`std::vector`**: `size` a `capacity`, `reserve`, `clear` (zachowuje pamięć), kiedy wektor alokuje i co
   się dzieje z referencjami do elementów przy realokacji.
5. **Układ struktur w pamięci**: `sizeof`, wyrównanie (alignment) i padding, linia cache 64 B,
   `std::is_trivially_copyable`, endianness.
6. **Niezdefiniowane zachowanie (UB)**: strict aliasing (`memcpy` zamiast `reinterpret_cast`), przesunięcie
   o ≥ 64 bity, przepełnienie `int`, wyjście poza tablicę; po co są sanitizery.
7. **Operacje bitowe**: `&`, `|`, `^`, `~`, `<<`, maski, `std::countl_zero` / `std::countr_zero`,
   `std::has_single_bit`.
8. **Szablony i lambdy**: `template <class T>`, dlaczego kod szablonu jest w nagłówku, lambda i jej `[&]` /
   `[=]`, referencja przekazująca `F&&`.
9. **`std::optional`, `std::span`, `std::array`, `std::unique_ptr`**: co który robi i dlaczego nie surowe
   wskaźniki.
10. **`constexpr`, `static_assert`, `noexcept`, `[[nodiscard]]`, `enum class`**.
11. **Wyjątki**: `throw`, `try` / `catch`, `std::runtime_error`, `std::system_error`; dlaczego gorąca pętla
    jest `noexcept`.
12. **Złożoność i cache**: O(1) tablica vs O(log n) `std::map`; dlaczego elementy obok siebie w pamięci są
    szybsze niż węzły drzewa rozrzucone po stercie.
13. **Kompilacja i linkowanie**: nagłówki vs pliki `.cpp`, jednostka kompilacji, co robi linker, CMake.
14. **Wątki (tu ich nie ma, ale padną pytania)**: `std::thread`, `std::mutex`, `std::atomic`, wyścig danych;
    dlaczego tu wystarcza jedna pętla `poll`.
15. **Gniazda POSIX**: kolejność wywołań dla serwera TCP (`socket`, `bind`, `listen`, `accept`) i klienta
    (`socket`, `connect`), UDP (`socket`, `bind`, `recv`), blokujące vs nieblokujące, `poll`.
