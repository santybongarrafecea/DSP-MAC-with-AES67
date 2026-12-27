# Prototipo: de-feedback por aislamiento de voz

Procesador para canales de voz que, en vez de perseguir frecuencias con filtros, estima qué
parte del micrófono es la voz directa y baja el resto (PA, sala, escenario). Está fuera del
mixer a propósito: es para decidir de oído si vale la pena integrarlo.

## Cómo funciona

- `src/defeedback.hpp`: el procesador, sin dependencias ni reservas de memoria al procesar.
  La red mira las últimas 1024 muestras y cambia los cortes cada 128, en bloques de 64 a 48 kHz.
  Los modelos nuevos aplican los cortes con una síntesis corta, que agrega 64 muestras: 2,7 ms en
  total con el bloque. Las versiones 1 y 2 usan un ecualizador de fase mínima, que no agrega
  latencia (1,3 ms) pero aísla algo peor: con los mismos pesos, entre 0 y 2 dB.
- Una red recurrente chica (unos 400 mil parámetros) da cada 2,7 ms una ganancia por banda, en
  94 bandas: de 47 Hz abajo y cada vez más anchas hacia los agudos. Una parte mira todo el
  espectro y reconoce la voz; otra, compartida entre bandas, busca tonos que insisten. Corre en
  la CPU.
- Dos controles, graves y agudos: 0 no hace nada, 1 es lo que estima la red, 2 es más agresivo.
- `src/sim.cpp`: simula el lazo completo micrófono, proceso, PA, sala y otra vez micrófono.
  Se usa para entrenar y para medir.

## Resultado (2026-12-25)

32 escenas simuladas, con voces y salas que no se usaron para entrenar (`train/evaluate.py`). El
procesador lee las dos versiones del modelo.

| | Versión 1 | Versión 2 |
|---|---|---|
| Red | solo la parte de todo el espectro | más la GRU compartida entre bandas |
| Margen antes de que el acople se descontrole (mediana / peor) | 12 / 2 dB | 14 / 2 dB |
| Margen con la voz todavía limpia (mediana) | 1 dB | 0 dB |
| Nivel de voz perdido sin acople (mediana / peor) | 0 / 1 dB | 0 / 11 dB |

- La versión 1 deja un tono debajo de la voz por encima del punto de acople.
- La versión 2 corta mejor los tonos fuertes, pero a veces confunde una nota sostenida con un
  acople. En conjunto no supera a la 1.
- Con el corte ideal de cada sala (`ideal_cut`) se podría subir unos 6 dB con la voz limpia,
  perdiendo unos 2 dB de nivel. La red todavía queda lejos, incluso con los datos de entrenamiento.
- Se probó un corte fijo donde el acople insiste, con reglas a mano, y ensuciaba la voz.

No está probado con un micrófono y un PA reales.

## Usarlo

El modelo entrenado no está en el repositorio, por la licencia de los datos (ver abajo).

```sh
cmake -S . -B build && cmake --build build
./build/defeedback model.bin entrada.wav salida.wav        # WAV a 48 kHz
./build/defeedback model.bin entrada.wav salida.wav 0.7 1  # graves 0,7 y agudos 1
./build/defeedback model.bin --medir                       # latencia y CPU
```

## Entrenar y medir

Datos: [OpenSLR 61](https://www.openslr.org/61/) (`ar_female.zip`, `ar_male.zip`),
[VocalSet](https://zenodo.org/records/10200775) (`vocalset.zip`) y
[MUSDB18](https://zenodo.org/records/1117372) (`musdb18.zip`). MUSDB18 es solo para uso no
comercial, así que un modelo entrenado con esto queda para uso personal.

```sh
pip install torch numpy scipy soundfile pyroomacoustics
export DF_LIB=build/libsim.so   # .dylib en macOS
python3 train/prepare.py zips datos
python3 train/saraga.py vivo                       # opcional: voces de shows en vivo
python3 train/live.py vivo datos modelo-previo.bin  # opcional: lo que se cuela en esos micrófonos
python3 train/train.py datos corrida --minutes 60
python3 train/evaluate.py datos corrida/model.bin
python3 train/compare.py datos corrida/model.bin   # más rápido
python3 train/demo.py datos corrida/model.bin audios
```
