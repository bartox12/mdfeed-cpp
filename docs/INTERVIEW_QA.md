# Pytania na rozmowę o tym projekcie

Krótkie odpowiedzi po polsku, z angielskimi terminami w nawiasach, bo rozmowa będzie po angielsku. Liczby
pochodzą z `results/` (dzień 2026-11-01, BTCUSDT, maszyna wirtualna z Linuxem na MacBooku Air).

## Projekt w skrócie

**1. Opowiedz w minutę, co zbudowałeś.**
Symulację tego, jak giełda rozsyła dane rynkowe. Publisher odtwarza prawdziwy dzień order booka BTCUSDT (79
mln aktualizacji) przez UDP multicast, z numerami sekwencyjnymi i celowym gubieniem paczek. Feed handler
wykrywa luki w numeracji, pobiera snapshot całej księgi z serwera przez TCP, odtwarza zbuforowane
wiadomości i wraca do synchronizacji. Księga to tablica indeksowana ceną z mapą bitową; cały dzień przetwarza
w 0,32 s (4 ns na aktualizację), a wynik zgadza się w 100% z moim projektem w Pythonie i z danymi
referencyjnymi Tardisa. Przy 1% zgubionych paczek handler odzyskał stan 18 422 razy i za każdym razem księga
była identyczna z odbudowaną od zera.

**2. Dlaczego to w ogóle problem? Co się dzieje, gdy zgubisz jedną wiadomość?**
Aktualizacja L2 mówi „na cenie p jest teraz q”. Jeśli zgubię jedną, poziom p ma złą wielkość aż do jego
następnej zmiany, a może już nigdy się nie zmienić (albo zostać poziom, który powinien zniknąć, i księga się
„skrzyżuje”). Nie wiem nawet, który poziom jest zły. Dlatego po luce nie wolno ufać księdze, dopóki nie
dostanę pełnego stanu z numerem sekwencyjnym.

## Sieć

**3. Dlaczego dane rynkowe idą przez UDP multicast, a nie TCP?**
Multicast: giełda wysyła paczkę raz, a sieć (switche) kopiuje ją do wszystkich subskrybentów, więc tysiąc
odbiorców kosztuje tyle co jeden i wszyscy dostają dane w tym samym momencie (to ważne dla uczciwości rynku).
TCP to połączenie jeden do jednego z potwierdzeniami i retransmisją: jeden wolny klient spowalnia nadawcę, a
zgubiony pakiet wstrzymuje wszystkie następne (head-of-line blocking). Przy danych rynkowych lepiej dostać
nowe dane od razu i naprawić lukę osobno.

**4. To po co TCP w ogóle?**
Do rzeczy, które muszą dojść w całości: snapshot przy odzyskiwaniu i zlecenia (order entry). Zlecenie nie
może zginąć ani przyjść w złej kolejności.

**5. Co dokładnie robi handler, gdy dostanie wiadomości 101, 102, 104?**
101 i 102 stosuje. Przy 104 oczekiwał 103: przechodzi w stan GAP_DETECTED, zapisuje 104 do bufora i prosi o
snapshot (RECOVERING). Wszystko, co przychodzi dalej, buforuje. Snapshot ma numer S, np. 110: ładuje go,
pomija z bufora wszystko ≤ 110, stosuje 111, 112, ... dopóki są kolejne. Jeśli dojdzie do końca bufora bez
dziury, jest znów SYNCED. Jeśli snapshot jest starszy od brakującej wiadomości (np. S = 102) albo w buforze
jest kolejna dziura, prosi o następny snapshot.

**6. Skąd wiesz, że zgubiłeś ostatnie wiadomości, skoro nic po nich nie przyszło?**
Z heartbeatów: gdy publisher nie ma danych, co 100 ms wysyła pakiet bez aktualizacji z numerem następnej
wiadomości. Na końcu sesji wysyła heartbeat „koniec sesji”, pięć razy, bo też może zginąć.

**7. Jak uniknąłeś problemu, że snapshot jest „w połowie” strumienia?**
Snapshot niesie numer S, do którego jest kompletny, a serwer dostaje każdy pakiet od publishera przez TCP
zanim ten pakiet pójdzie przez UDP, więc serwer nigdy nie jest za handlerem. Handler wyrzuca z bufora to, co
już jest w snapshocie. Do tego snapshot niesie dwa bity stanu księgi (czy trwa snapshot giełdy), bo inaczej
kolejny wiersz snapshotu giełdy wyczyściłby księgę.

**8. Co to multicast na localhost i co musiałeś ustawić?**
Wysyłam na adres grupy 239.255.0.1. Nadawca: `IP_MULTICAST_IF` = 127.0.0.1 (wysyłaj przez interfejs pętli
zwrotnej, bo macOS domyślnie wybierze Wi-Fi), `IP_MULTICAST_LOOP` = 1 (dostarczaj na ten sam komputer),
TTL = 1 (nie wychodź poza sieć lokalną). Odbiorca: `bind` na port i `IP_ADD_MEMBERSHIP` (dołączenie do grupy) na
127.0.0.1. W prawdziwej sieci dołączenie do grupy wysyła komunikat IGMP do switcha.

**9. Dlaczego pakiet ma najwyżej 45 aktualizacji?**
Ramka Ethernet to 1500 bajtów (MTU); minus 20 bajtów nagłówka IP i 8 UDP zostaje 1472. 16 bajtów nagłówka +
45 x 32 = 1456 się mieści. Większy datagram zostałby podzielony na fragmenty IP, a zgubienie jednego
fragmentu gubi cały datagram.

**10. Przy pełnej prędkości zgubiłeś 1,5% wiadomości, choć niczego nie wyrzucałeś celowo. Dlaczego?**
Bufor odbiorczy gniazda w jądrze miał tylko 416 KB (limit `net.core.rmem_max` tej maszyny, choć prosiłem o
8 MB). Publisher wysyłał 7,4 mln aktualizacji na sekundę; gdy handler na chwilę nie dostał procesora, bufor
się przepełnił i jądro wyrzucało datagramy. To typowy sposób, w jaki naprawdę giną dane UDP (wolny
konsument), a nie sieć. Handler wykrył 211 luk i wszystkie naprawił. Rozwiązania: większy bufor
(`sysctl`), szybsze czytanie (`recvmmsg`, osobny rdzeń, busy polling), kernel bypass.

**11. Co to Nagle i `TCP_NODELAY`?**
Algorytm Nagle'a wstrzymuje małe paczki TCP, żeby wysłać je razem (mniej nagłówków). Dla krótkiego zapytania
o snapshot to czyste opóźnienie, więc go wyłączam opcją `TCP_NODELAY`.

**12. TCP to strumień bajtów. Jak serwer rozpoznaje pakiety?**
Ramkowaniem (framing): każdy pakiet zaczyna się nagłówkiem z liczbą aktualizacji, więc wiem, ile bajtów ma
cały. Czytam do bufora, przetwarzam wszystkie kompletne pakiety, a resztę przesuwam na początek i czekam na
kolejne bajty. Jedno `recv` może zwrócić półtora pakietu.

## Order book i struktury danych

**13. Jaką strukturę ma księga i dlaczego?**
Każda strona to tablica indeksowana ceną w tickach (wartość = wielkość) w oknie 2^21 ticków wokół pierwszej
ceny, mapa bitowa (1 bit na cenę: niepusty poziom) i mały posortowany wektor na ceny spoza okna. Aktualizacja
to jeden zapis do tablicy i jednego bitu, O(1). Wybór wynika z danych: aktualizacje lądują daleko od
najlepszej ceny (tylko 4,8% w odległości do 10 ticków, 17% od 10 do 100 tys. USDT od niej), strona ma do
23 722 poziomów, a okno 2^21 ticków obejmuje wszystkie aktualizacje dnia poza 273.

**14. Jaka jest złożoność operacji?**
Aktualizacja O(1). Najlepsza cena O(1) (trzymam jej indeks). Usunięcie najlepszego poziomu: szukanie
następnego niepustego bitu, O(odległość / 64) słów; w 96% przypadków następny poziom jest 1-9 ticków dalej,
najdalej 1210 ticków, czyli ok. 19 słów. Top N: O(N + liczba pustych słów po drodze). Ceny spoza okna:
O(log n) wyszukiwanie w wektorze, ale to 273 aktualizacje na 79 mln.

**15. Dlaczego nie `std::map`?**
`std::map` to drzewo czerwono-czarne: O(log n), przy 20 000 poziomów ok. 15 skoków po wskaźnikach do węzłów
rozrzuconych po stercie, czyli potencjalnie 15 chybień w cache (cache miss) i alokacja przy każdym nowym
poziomie. Tablica to jeden zapis do pamięci, która w dużej części siedzi w cache. W testach `std::map` służy
jako wolny, ale oczywiście poprawny wzorzec do porównania.

**16. Po co mapa bitowa, skoro jest tablica?**
Żeby szybko znaleźć następny poziom po zniknięciu najlepszego. Bez niej trzeba by sprawdzać ceny po jednej
(projekt w Numbie tak robi). Z nią sprawdzam 64 ceny jedną operacją, a pozycję bitu daje jedna instrukcja
(`countl_zero`).

**17. Co jeśli cena wyjdzie poza okno?**
Rzadkie poziomy spoza okna trafiają do posortowanego wektora. Jeśli najlepsza cena zbliży się do brzegu okna
(1/8 szerokości), okno jest przesuwane tak, żeby była w środku (re-centering). Tego dnia nie zdarzyło się to
ani razu; testy wymuszają to oknami 64 i 256 ticków.

**18. Dlaczego ceny jako liczby całkowite?**
W `double` nie da się dokładnie zapisać 0,1, więc `0.1 + 0.2 != 0.3`: dwie „równe” ceny mogą się różnić na
ostatnim bicie i nie trafić w ten sam klucz albo indeks. Tick jest liczbą całkowitą, więc porównania są
dokładne, a cena może być indeksem tablicy. Konwerter sprawdza, że każda cena i wielkość to całkowita liczba
ticków i lotów.

**19. Dlaczego unikasz alokacji w gorącej pętli i jak to sprawdziłeś?**
`malloc`/`new` kosztuje dziesiątki nanosekund, czasem dużo więcej (blokada, prośba do systemu o pamięć), a
cała aktualizacja trwa 4 ns; do tego daje nieprzewidywalne opóźnienia w ogonie. Więc wszystko jest
przydzielone w konstruktorze. Sprawdzam to, podmieniając globalny `operator new` na wersję z licznikiem: test
na 50 000 aktualizacji i benchmark na całym dniu pokazują 0 alokacji.

**20. Dlaczego rekord ma 32 bajty i jak go czytasz z bufora?**
32 bajty: dwa rekordy na linię cache 64 B, brak paddingu, stały rozmiar, więc rekord n jest pod adresem n x 32.
Czytam przez `std::memcpy` do struktury: rzutowanie wskaźnika na bufor bajtów (`reinterpret_cast`) to w C++
niezdefiniowane zachowanie (strict aliasing), a `memcpy` o stałym rozmiarze kompilator i tak zamienia na
jedno przepisanie. `static_assert` pilnuje rozmiaru i przesunięć pól.

## Pomiary

**21. Jak mierzyłeś opóźnienie i co znaczy p99?**
Zegarem monotonicznym (`steady_clock`) przed i po każdej aktualizacji, wyniki do histogramu z kubełkiem na
nanosekundę (bez alokacji). p99 to wartość, poniżej której (włącznie) jest 99% pomiarów: mówi o „prawie
najgorszym” przypadku, czyli o tym, co widzi strategia w złych chwilach, a nie o średniej. Na Apple Silicon
zegar tyka co 41,7 ns, dłużej niż przeciętna aktualizacja (4 ns), więc pojedyncza aktualizacja ma wynik 0
albo 42 ns: p50 = 0, p99 = 42 ns, p99,9 = 84 ns. Dlatego mierzę też całe eventy: p50 83 ns, p99 583 ns.

**22. Skąd biorą się maksima rzędu setek mikrosekund?**
Z systemu, nie z księgi: przerwanie, wywłaszczenie procesu przez scheduler (tu dodatkowo maszyna wirtualna).
W pętli nie ma alokacji, blokad ani wywołań systemowych. W produkcji: przypięcie wątku do rdzenia
(`isolcpus`, affinity), wyłączenie oszczędzania energii, brak innych procesów na tym rdzeniu.

**23. Jak uczciwie porównałeś C++ z Pythonem/Numbą?**
Ten sam plik, ta sama maszyna, uruchomione po sobie, ta sama praca (każda aktualizacja i po każdym evencie
kopia 3 najlepszych poziomów na stronę), ten sam rozmiar kawałków, mediana z 5 przebiegów, bez czasu
kompilacji Numby i bez czytania plików po obu stronach. Kernel Numby jest niezmieniony z mojego projektu.
Wynik: 0,363 s vs 0,559 s, czyli 1,54 raza. Nie 100 razy, bo wersja w Numbie to już dobra struktura
(płaska tablica, O(1)); różnicę prawdopodobnie robią mapa bitowa, liczby całkowite zamiast `float64` i brak
małych alokacji na każdy event, ale nie mierzyłem tego osobno.

**24. Skąd wiesz, że księga jest poprawna?**
Trzy niezależne porównania, wszystkie 100%: z wynikiem projektu w Pythonie po każdym z 3 242 441 eventów (top
3), ze snapshotami top 25 Tardisa (20 714 pełnych i 2 071 374 dla top 3) i z 1 439 837 kwotowaniami Tardisa.
Do tego 0 skrzyżowanych ksiąg, testy jednostkowe z `std::map` jako wzorcem i hashe całej księgi w
checkpointach handlera, sprawdzone odtworzeniem dnia bez sieci.

**25. Ile trwa odzyskanie stanu i z czego się składa?**
Przy tempie 1 mln aktualizacji/s: mediana 272-316 µs, p99 347-464 µs, maksimum 2-3 ms. Składa się z:
zapytania TCP, przygotowania przez serwer snapshotu ok. 39 000 poziomów (630 KB; mediana 97-117 µs),
przesłania go, wczytania do księgi i odtworzenia zbuforowanych wiadomości.

## C++ i praktyki

**26. Co to RAII i gdzie go używasz?**
Zasób należy do obiektu i jest zwalniany w destruktorze, automatycznie, także przy wyjątku. `net::Socket`
zamyka deskryptor, `FilePtr` (`std::unique_ptr` z własnym usuwaczem) zamyka plik, `std::vector` zwalnia
pamięć. W kodzie nie ma ani jednego ręcznego `delete` ani `close` poza destruktorem.

**27. Dlaczego `Socket` nie da się skopiować, a da się przenieść?**
Kopia oznaczałaby dwa obiekty z tym samym deskryptorem i dwa `close`; drugi mógłby zamknąć coś innego, co
dostało ten numer. Przeniesienie (move) przekazuje deskryptor nowemu obiektowi, a staremu wpisuje -1, więc
dokładnie jeden obiekt jest właścicielem.

**28. Po co sanitizery i co by złapały?**
AddressSanitizer: wyjście poza tablicę, użycie zwolnionej pamięci, wycieki. UndefinedBehaviorSanitizer:
przepełnienie liczby ze znakiem, przesunięcie bitowe o ≥ szerokość typu (stąd osobny przypadek bitu 63),
`memcpy` z pustym wskaźnikiem. Wszystkie 49 testów przechodzi z oboma.

**29. Dlaczego logika handlera nie ma w sobie gniazd?**
Żeby dało się ją testować bez sieci i deterministycznie: test sam decyduje, które wiadomości „dochodzą”, i sam
odgrywa serwer snapshotów. Dzięki temu każdy przypadek (duplikat, spóźniony start, stary snapshot, dziura w
trakcie odzyskiwania, przepełnienie bufora) ma swój test, a losowy test sprawdza 0-50% strat.

**30. Co byś zmienił w prawdziwym systemie produkcyjnym?**
Dwa identyczne strumienie multicast A/B z różnych sieci, łączone po numerach (większość strat znika bez
odzyskiwania); retransmisja zakresu numerów dla małych luk, snapshot tylko dla dużych i dla spóźnionych;
kernel bypass (Solarflare ef_vi, DPDK) albo przynajmniej busy polling i `recvmmsg`; przypięte rdzenie i
znaczniki czasu z karty sieciowej; wiele instrumentów i kanałów; serwer snapshotów, w którym wolny klient nie
blokuje przetwarzania strumienia.
