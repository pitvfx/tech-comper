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

## Ergebnisse (1280×720, Frame 210, Offset 10 → 20 Samples/Pixel, 2 vCPU Cloud-VM, keine GPU)
Laufzeit ohne Datei-I/O, bestes von 3 Läufen. Messrauschen der VM ca. ±20 %.

| Engine | Ausführung | 1 Thread | 2 Threads | Kompilieren |
|---|---|---|---|---|
| C++ nativ, Rotationen vorberechnet | Referenz, keine Expression | 0,85 s | 0,39 s | – |
| C++ nativ, wörtlich wie Expression | Referenz, keine Expression | 1,38 s | 0,70–0,93 s | – |
| **Numba (Python-Syntax)** | LLVM-JIT | 1,42 s | 0,71 s | ~6–7 s |
| **Numba, Matrix-Variante** | LLVM-JIT | 0,78 s | **0,38 s** | ~6–7 s |
| **LuaJIT** | Tracing-JIT | 1,84 s | 0,80 s | < 1 ms |
| **LuaJIT, Matrix-Variante** | Tracing-JIT | 0,84 s | 0,60 s | < 1 ms |
| ExprTk (C++) | AST-Interpreter | 17,1 s | 11,3 s | ~1,5 ms |
| ExprTk, Matrix-Variante | AST-Interpreter | 18,5 s | 9,6 s | ~1,5 ms |
| CPython | Interpreter | ~179 s (hochgerechnet) | – | – |

Alle Ausgaben sind bitgleich mit der C++-Referenz (max. Differenz 0,0). Gegenüber der Ground
Truth (Originalframe, statische Szene) beträgt der mittlere Fehler 0,004; Abweichungen gibt es
nur an Texturkanten (bilineare Interpolation). Abdeckung 99,95 %.
