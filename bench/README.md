# Benchmark: Reprojektions-Cleanup als Pixel-Expression

Testet, wie schnell verschiedene Expression-Engines einen typischen VFX-Cleanup ausführen.
Der Host stellt nur **Werte** bereit; der komplette Ablauf ist **Nutzer-Expression**.

## Aufgabe
Für jeden Pixel von Frame `frame`: Tiefe → Weltposition, dann für jeden Offset-Frame in
`[frame-offset, frame+offset]` (ohne `frame`) rückprojizieren, Verdeckung prüfen, RGB bilinear
sampeln, Mittelwert ausgeben. `a` = Anteil gültiger Samples.

## Was der Host bereitstellt (alles andere schreibt der Nutzer)
| Name | Bedeutung |
|---|---|
| `x, y, width, height, frame, offset` | Pixel (0 = oben links), Bildgröße, Ziel-Frame, Offset |
| `pix(f, c, ix, iy)` | Pixelwert, `c`: 0=R 1=G 2=B (ACEScg) 3=depth (cm, Kamera-Z). Koordinaten werden geklemmt |
| `cam(f, k)` | `k`: 0 focal mm, 1–2 sensor mm, 3–5 pos, 6–8 rot (Grad, Reihenfolge xzy) |
| `cam(f, 9..17)` | nur Matrix-Variante: Rotationsmatrix Kamera→Welt (R = Ry·Rz·Rx), vom Host vorberechnet |

Konventionen: Y oben, Kamera schaut entlang −Z, Pixelmitte bei +0.5, Sensorbreite ↔ Bildbreite,
keine Linsenverzeichnung. Verdeckungstest: |depth(nächster Pixel) − projizierte Tiefe| ≤ 1 %.

## Struktur
```
expr/      Nutzer-Expressions: reproject.{exprtk,lua,py} und *_matrix.* (Kameramatrix statt sin/cos)
cpp/       native.cpp (handgeschriebene Referenz), exprtk_host.cpp (ExprTk-Interpreter)
python/    host_lua.py (LuaJIT über lupa, FFI-Zeiger), host_python.py (Numba-JIT bzw. CPython)
gen/       generate.py: synthetische EXR-Sequenz (RGBA + depth.Z) + camera.json
common/    prep.py (EXR → Rohwerte), compare.py (Prüfung gegen Referenz + Ground Truth)
results/   Messwerte, Validierung, Vergleichsbild
```

## Ausführen
```
pip install numba OpenEXR lupa numpy pillow
git clone --depth 1 https://github.com/ArashPartow/exprtk.git third_party/exprtk
./run_all.sh [frame=210] [offset=10] [threads] [width=1280] [height=720]
```
Für echtes Footage: `data/exr/plate.####.exr` (Kanäle RGBA + depth.Z) und `data/camera.json`
im Format von `gen/generate.py` ablegen, dann `common/prep.py` und die Engines starten.

## Ergebnisse (1280×720, Frame 210, Offset 10 → 20 Samples/Pixel, Ryzen 5 5500U 6 Kerne/12 Threads, GCC 11.4, keine GPU)
Laufzeit ohne Datei-I/O, bestes von 3 Läufen, je Konfiguration ein Durchlauf von `run_all.sh`.
12 Threads = alle logischen Kerne (inkl. SMT).

| Engine | Ausführung | 1 Thread | 12 Threads | Kompilieren |
|---|---|---|---|---|
| C++ nativ, Rotationen vorberechnet | Referenz, keine Expression | 0,65 s | 0,107 s | – |
| C++ nativ, wörtlich wie Expression | Referenz, keine Expression | 1,54 s | 0,243 s | – |
| **Numba (Python-Syntax)** | LLVM-JIT | 1,31 s | 0,217 s | ~9 s |
| **Numba, Matrix-Variante** | LLVM-JIT | **0,50 s** | **0,087 s** | ~9,5 s |
| **LuaJIT** | Tracing-JIT | 1,63 s | 0,262 s | < 1 ms |
| **LuaJIT, Matrix-Variante** | Tracing-JIT | 0,84 s | 0,124 s | < 1 ms |
| ExprTk (C++) | AST-Interpreter | 20,7 s | 4,80 s | ~1 ms |
| ExprTk, Matrix-Variante | AST-Interpreter | 19,3 s | 4,62 s | ~1 ms |
| CPython | Interpreter | ~315 s (hochgerechnet) | – | – |

Die JITs und C++ skalieren mit 12 Threads etwa 6×, ExprTk nur etwa 4,3×. Numba (Matrix) ist
schneller als die native C++-Referenz; die Referenz ist also keine Obergrenze (vermutlich
optimiert LLVM die Zugriffe besser als GCC 11). Die Matrix-Variante (Rotationen pro Frame statt
pro Pixel) bringt bei C++ und den JITs 1,9–2,6×, bei ExprTk kaum etwas (der Interpreter-Overhead
überwiegt).

Ein früherer Lauf auf einer 2-vCPU-Cloud-VM (Messrauschen ca. ±20 %) zeigte ähnliche Verhältnisse
bei 1 Thread: C++ vorberechnet 0,85 s, Numba Matrix 0,78 s, LuaJIT Matrix 0,84 s, ExprTk 17,1 s.

Alle Ausgaben sind bitgleich mit der C++-Referenz (max. Differenz 0,0). Gegenüber der Ground
Truth (Originalframe, statische Szene) beträgt der mittlere Fehler 0,004; Abweichungen gibt es
nur an Texturkanten (bilineare Interpolation). Abdeckung 99,95 %.

## Port in die Engine
`tests/bench_reproject.cpp` + `tests/reproject_scene.h`: Szene (Port von `gen/generate.py`) als
Source-Node, Cleanup als natives C++ über `TileView`. Ausgabe bitgleich mit `out/cpp_native_hoisted.f32`
(Zeilen gespiegelt, Engine ist y-oben). Threads bekommen 16-Zeilen-Streifen statt ganzer Tiles.

Ryzen 5 5500U, GCC 11.4, Preset `release-native` (`-O3 -march=native`), Mittelwert aus 20 Läufen:

| Variante | 1 Thread | 12 Threads | zum Vergleich: C++ nativ oben |
|---|---|---|---|
| vorberechnet (Matrix pro Frame) | 0,75 s | 0,113 s | 0,65 s / 0,107 s |
| wörtlich (sin/cos pro Pixel) | 1,51 s | 0,239 s | 1,54 s / 0,243 s |

21 Frames als Views bereitstellen: 31 µs. Der Rest zum nativen C++ (ca. 15 % bei 1 Thread) kommt
von planaren Kanälen und der Tile-Suche pro Zugriff. Mit dem Preset `release` (ohne `-march=native`)
waren es 0,94 s / 0,142 s bzw. 1,72 s / 0,281 s.

```
cmake --preset release-native && cmake --build --preset release-native -j
./build/release-native/tests/tc_tests "Reprojection cleanup 1280*"
```

## Messen (`output` / `measure`, 2026-12-28)
`tests/bench_measure.cpp`: der `measure`-Block über eine gecachte Plate (ein Regler ändert sich, nur
die Messung läuft neu). Bester von 10 Läufen, `release-native`, Ryzen 5 5500U:

| Messung | 1080p, 12 / 1 Threads | 4K, 12 / 1 Threads |
|---|---|---|
| Anzahl (`if (...) n += 1`) | 1,2 / 5,8 ms | 5,4 / 35 ms |
| Summe eines vec3 | 1,2 / 4,2 ms | 3,6 / 16,5 ms |
| Minimum und Maximum | 1,4 / 4,8 ms | 4,1 / 19 ms |
| zum Vergleich: Schleife in Pixel (0, 0) | 5,3 / 5,3 ms | – |

Skripte ohne `output` sind unverändert schnell (A/B abwechselnd gegen einen Build vom 16.12.2026,
zwei Runden: `"Fusion 1080p sampled*"` und das 1080p-Re-Render mit Schritt 1, 2, 4: innerhalb der
Streuung).

```
./build/release-native/tests/tc_tests "[measure][!benchmark]"
```
