# DSP para Mac con AES67

Host de plugins (Waves y otros) para FOH que recibe y envía audio a consolas Dante
(Yamaha CL5, Allen & Heath dLive) en modo AES67, sin placas externas: solo la
Ethernet de la Mac.

El diseño completo, las alternativas evaluadas y las estimaciones de latencia están en el
documento de arquitectura del proyecto.

## Estado

- Fase 1, reloj PTP: lista (probada con master simulado; falta probar con la CL5).
- Fase 2, audio AES67 16x16: lista (probada de punta a punta en red local; falta probar con la CL5).
- Fase 3, plugins Audio Unit (Waves) y procesadores propios: lista (probada en CI de macOS con plugins de Apple; falta probar con Waves).
- Fase 4, mixer con control web, escenas, grupos de delay y plugins VST3: lista (probada en navegador con el modo demo y un VST3 de prueba; falta probar con Waves y la CL5).

## Fase 1: reloj PTP

Esta fase engancha la Mac al reloj PTPv2 de la consola. Sin esto no se puede mandar ni
recibir AES67, porque cada paquete de audio lleva un timestamp en ese reloj.

- `src/ptp/messages.*`: lectura y armado de mensajes PTPv2 (Sync, Follow_Up, Delay_Req,
  Delay_Resp, Announce).
- `src/ptp/slave.*`: esclavo E2E. Elige el mejor master por sus Announce, mide la demora
  de red y calcula el offset. No depende de sockets, así que se prueba con un master simulado.
- `src/ptp/servo.*`: estima offset y deriva con una regresión lineal sobre ~32 s de muestras
  y descarta picos (outliers). No modifica el reloj del sistema: el motor de audio le
  pregunta "qué hora PTP es ahora".
- `src/net/*`: sockets multicast 224.0.1.129, puertos 319 y 320, con timestamp de recepción
  del kernel (`SO_TIMESTAMP_MONOTONIC` en macOS, `SO_TIMESTAMPNS` en Linux).
- `tools/ptpmon`: herramienta de línea de comandos para medir el enganche contra la consola.
- `tools/fake_master.py`: master PTP de prueba, para probar sin consola.

## Compilar

Requiere Xcode Command Line Tools (`xcode-select --install`) y CMake (`brew install cmake`).

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## Probar contra la CL5

1. En Dante Controller, en la CL5: pestaña **AES67 Config**, activar AES67 y reiniciar
   (si la pestaña no aparece, hay que actualizar el firmware de la consola).
2. Conectar la Mac por cable a la misma red Dante primaria. Nada de Wi-Fi.
3. Ver el nombre de la interfaz Ethernet con `ifconfig` (por ejemplo `en0` o `en7` si es un
   adaptador USB/Thunderbolt).
4. Correr:

```sh
./build/ptpmon --iface en0 --csv cl5.csv --duration 600
```

Qué esperar:

- `BUSCANDO`: no llegan Announce del master. Revisar que AES67 esté activo y que el switch
  no filtre multicast.
- `CALIBRANDO`: hay master, el estimador está juntando muestras (unos segundos).
- `ENGANCHADO`: listo. `jitter` es la dispersión de las mediciones; por debajo de ~50 us
  es bueno para AES67 con paquetes de 1 ms. `deriva` es la diferencia de frecuencia entre
  el cristal de la Mac y la consola (típicamente menos de ±50 ppm).

Si hay otro software PTP o un driver AES67 corriendo en la Mac (por ejemplo Neumann VAD o
Dante Virtual Soundcard), cerrarlo antes: comparten los puertos 319 y 320.

### Sin consola

En la misma Mac, en dos terminales:

```sh
python3 tools/fake_master.py --iface-ip <ip de en0>
./build/ptpmon --iface en0 --multicast-loop
```

El master de prueba usa timestamps de Python, así que su jitter es peor que el de la consola.

## Fase 2: audio AES67

- `src/aes67/`: RTP, muestras L24, SDP, SAP y el buffer de recepción, que ubica cada paquete
  según su timestamp (el orden de llegada no importa) y completa con silencio lo que falta.
- `src/engine/aes67_engine.*`: el motor. Un hilo de tiempo real despierta cada 1 ms al ritmo
  del reloj PTP, lee 48 muestras de cada flujo de entrada, llama al procesamiento y envía
  los flujos de salida. Las salidas se anuncian por SAP, así que aparecen en Dante Controller.
- `src/engine/discovery.*`: busca flujos AES67 anunciados en la red.
- `tools/aes67-sapls`: lista los flujos AES67 de la red.
- `tools/aes67-dsp`: el host sin plugins todavía: pasa las entradas a las salidas con
  ganancia, o genera un tono de prueba.

Latencia del sistema con los valores por defecto: buffer de recepción 2,5 ms + bloque 1 ms +
recepción de Dante 2 ms = 5,5 ms. Con `--link-offset-ms 1.5` baja a 4,5 ms si la red
y la Mac lo aguantan (mirar que "faltan" y "tarde" queden en cero).

### Probar con la CL5

1. En la CL5, por Dante Controller: activar AES67 y crear dos flujos multicast de transmisión
   marcados como "AES67", de 8 canales cada uno (por ejemplo, las salidas que se quieren procesar).
2. Ver qué flujos aparecen en la Mac:

```sh
./build/aes67-sapls --iface en0
```

3. Correr el DSP con esos dos flujos (alcanza con una parte del nombre):

```sh
./build/aes67-dsp --iface en0 --rx "<nombre flujo 1>" --rx "<nombre flujo 2>"
```

4. En Dante Controller van a aparecer "MacDSP 1-8" y "MacDSP 9-16" como flujos AES67:
   suscribirlos a las entradas de la CL5.

Para probar solo la salida, sin entradas: `./build/aes67-dsp --iface en0 --tone 1000`
genera un tono de 1 kHz a -12 dBFS en las 16 salidas.

### Sin consola

Con el master de prueba corriendo, en tres terminales de la misma Mac:

```sh
python3 tools/fake_master.py --iface-ip <ip de en0>
./build/aes67-dsp --iface en0 --multicast-loop --tone 1000 --tx-name Tono --tx-group 239.69.1.101
./build/aes67-dsp --iface en0 --multicast-loop --rx "Tono 1-8" --rx "Tono 9-16" --tx-group 239.69.1.201
```

El segundo debe mostrar pico de -12 dBFS y "faltan 0 muestras".

## Fase 3 y 4: plugins y mixer con control web

`aes67-dsp` tiene un mixer de 16 canales que se maneja desde el navegador (Mac, tablet o
celular en la misma red):

```
./build/aes67-dsp --iface en0 --rx "CL5" --tx-name "Mac DSP" --state ~/mixer.json
# abrir http://<IP de la Mac>:8080
```

Cada canal tiene, de arriba a abajo: entrada, meter de entrada, bypass del canal, 8 slots
de plugins, meter de salida, mute, nombre, grupo de delay y el recuadro de uso total.

- **Slots**: tocá `+` para elegir un plugin. Tocá un plugin para ver y cambiar sus
  parámetros (con buscador; doble clic en un control vuelve al valor por defecto). El botón
  chico de la izquierda lo bypassea. Mantenelo apretado (o clic derecho) para subirlo,
  bajarlo, reemplazarlo o quitarlo.
- **Colores**: al lado de cada plugin, un recuadro muestra cuánto DSP usa y cuánta latencia
  agrega (verde, amarillo, naranja, rojo). El recuadro de abajo del canal hace lo mismo con
  el canal entero.
- **Grupos de delay** (DLY 1 a 3): los canales de un grupo salen alineados con el más lento
  del grupo, para que no haya filtro peine al sumarlos en la consola. Un plugin en bypass
  conserva su latencia, así el grupo no se desalinea.
- **Escenas**: elegí un número, `Guardar` guarda la configuración; doble clic la carga.
- Con `--state archivo.json` todo (plugins, parámetros, nombres, escenas) se guarda solo y
  se recupera al reiniciar.

### Plugins

Al arrancar se buscan los plugins instalados, como hace un DAW:

- **Audio Unit** (solo macOS): la misma lista que ve Logic. Waves aparece así.
- **VST3** (macOS y Linux), con el SDK oficial de Steinberg (licencia MIT): carpetas estándar
  (`/Library/Audio/Plug-Ins/VST3`, `~/Library/Audio/Plug-Ins/VST3`; en Linux `~/.vst3`,
  `/usr/lib/vst3`) y las que se agreguen con `--vst3-path`.
- Los nombres se muestran completos, sin "Mono"/"Stereo"; el motor elige la variante
  según el canal. Si un plugin existe en AU y VST3, aparecen los dos con su etiqueta.
- Cada VST3 se carga en un proceso aparte, con tiempo límite (20 s, `--scan-timeout`). Si
  uno se cuelga o se cae, se saltea y aparece en la consola y al final de la lista de
  plugins de la UI. El programa principal no carga ningún plugin hasta que lo insertás.
- El resultado se guarda en un caché (`~/Library/Caches/dsp-aes67/plugin-scan.json`), así el
  siguiente arranque es inmediato y solo se escanean los plugins nuevos o actualizados.
  `--rescan-plugins` vuelve a escanear todo; `--no-plugin-scan` arranca solo con los
  procesadores propios.

Waves necesita la licencia activada en Waves Central en la misma Mac.

Herramientas extra: `./build/au-list` lista los Audio Units (`--params "<nombre>"` muestra
sus parámetros y latencia).

### Probar sin consola

```
./build/aes67-dsp --demo          # http://localhost:8080
```

El modo demo no usa la red: genera señales de prueba en las 16 entradas y agrega plugins
"Demo" que simulan uso de DSP y latencia, para ver los colores y los grupos de delay.

### Protocolo de control

La UI habla JSON por WebSocket (`ws://<ip>:8080/ws`); está documentado en
`src/control/mixer_api.hpp`, así una app de escritorio o de celular puede usar el mismo
protocolo.

### Interfaz original de los plugins

Tocando un plugin se abre el panel de parámetros. Desde ahí:

- **Abrir en la Mac**: abre la ventana propia del plugin (AU o VST3) en la pantalla de la Mac.
  Lo que cambies ahí llega al audio y a la UI web.
- **Ver la interfaz acá**: transmite esa ventana al navegador como video (JPEG por WebSocket)
  y reenvía clics, arrastres, rueda y teclado. Shift+Esc cierra el visor. Solo se captura
  mientras hay alguien mirando, así que no gasta CPU el resto del tiempo.

La primera vez, macOS pide permiso de **Grabación de pantalla** para `aes67-dsp`
(Configuración del Sistema > Privacidad y seguridad). Sin ese permiso se usa una captura
alternativa que no muestra bien los plugins que dibujan con OpenGL o Metal.
`--no-gui` desactiva todo esto (útil para correr por SSH).

### Placas de audio (USB) y versiones DSP Server / DSP Local

Además de AES67, el audio puede entrar y salir por cualquier placa de Core Audio (USB,
Thunderbolt, la de la Mac o un dispositivo agregado). Se elige en **Audio y MIDI** (botón arriba a
la derecha de la UI web), o por línea de comandos:

```
./build/aes67-dsp --list-devices
./build/aes67-dsp --audio coreaudio --device "Babyface" --sample-rate 48000 --buffer 64
```

La entrada y la salida de cada canal se eligen con los selectores de arriba y de abajo del canal
(varios canales a la misma salida se suman). El botón **ST** pasa el canal a estéreo: la entrada
mono se abre a L y R, los plugins se recargan en estéreo (conservan sus parámetros) y aparece un
segundo selector para la salida R. Sirve, por ejemplo, para una reverb en un canal mono.
La configuración se guarda en `~/Library/Application Support/DSP AES67/config.json`; al aplicarla
el programa se reinicia solo y los canales y plugins quedan como estaban.

En macOS también se compilan dos apps en `build/`:

- **DSP Server.app**: no carga el mixer en la Mac. Solo muestra una ventanita para elegir audio
  y MIDI, con el estado y la dirección del control web. Todo lo demás se hace desde el navegador.
- **DSP Local.app**: el mismo motor con el mixer en una ventana propia. Se puede usar desde el
  navegador al mismo tiempo.

La primera vez macOS pide permiso de micrófono para leer las entradas de la placa. MIDI: por
ahora se elige la entrada y se ve la actividad; asignar controles viene después.

### Afinación y tonalidad global

Arriba de cada canal hay un slot **AFINACIÓN** que solo acepta plugins de afinación (Auto-Tune,
Waves Tune, Melodyne y similares; se reconocen por el nombre) y se procesa antes que los demás.
El panel **TONALIDAD** de la derecha elige nota, alteración (♭ ♮ ♯) y escala, y la aplica a la vez
a todos los plugins de ese slot: busca en cada uno el parámetro de tónica ("Key", "Root") y el de
escala ("Scale") y el valor cuyo texto coincide ("C#", "Db", "Minor"...). Abajo del panel se ve en
cuáles funcionó. La tonalidad se guarda en las escenas (cada canción puede tener la suya) y un
afinador nuevo la toma al cargarse. En modo demo hay un "Demo Tune" para probarlo.

### TAP: tempo general para los delays y predelays

En la barra de arriba, **TAP** marca el tempo del proyecto (también en el teléfono, en todas las
páginas). Al lado, los BPM abren la lista de los delay time y predelay de los plugins cargados: en
cada uno se elige la figura que sigue (1/4, 1/8 con puntillo, 1/64...) o "Sin vincular". Ahí también
se escribe el tempo a mano, o se lo lleva a la mitad o al doble.

- Nada se vincula solo: un plugin nuevo conserva sus tiempos hasta que se le elige una figura.
- Los parámetros se reconocen por el nombre ("Delay", "Pre-Delay", "Time" en un delay) y porque
  muestran ms o segundos. Cualquier otro tiempo se puede vincular desde el panel de parámetros.
- Si la figura no entra en el rango del plugin, se usa la mitad (o el doble) y la lista lo avisa.
- Los plugins con sincronización propia (modo "Host" o "Sync") también reciben este tempo.
- El tempo y los vínculos se guardan en las escenas y en el show: cada canción puede tener los suyos.

En modo demo están "Demo Delay" y "Demo Hall" para probarlo.

## De-feedback

Arriba de todo en cada canal, el botón **DE-FEEDBACK** activa y desactiva el supresor de acople. Se
procesa primero, antes de la afinación y de los 8 slots: así recibe el micrófono sin comprimir y no
recorta las colas de reverbs y delays. No tiene parámetros. La primera vez carga el propio, una red
neuronal que aísla la voz; con la flecha se elige otro plugin para ese lugar o se quita.

- Después de la red, filtros angostos bajan las frecuencias que igual acoplan: buscan un tono fijo que
  no se apaga, lo bajan de a 6 dB (hasta 24) y lo sueltan de a poco a los 10 s. No agregan latencia.
  Al desactivar el botón se olvidan los cortes.
- El botón de la curva (o la flecha, *Ver espectro en vivo*) abre la vista del canal: lo que llega al
  micrófono y lo que sale, si la voz está abierta o cerrada, cuánto baja la red en cada frecuencia y
  los acoples que se están filtrando, con su frecuencia y sus dB. "Voz abierta" quiere decir que la
  red deja pasar al menos un quinto de la zona de la voz (200 Hz a 5 kHz). Solo trabaja mientras está
  abierta; no agrega latencia.
- Desactivado sigue corriendo, para que al activarlo actúe enseguida y sin clicks: usa DSP y suma
  latencia hasta que se quita con la flecha. En los canales donde nunca se tocó no gasta nada.
- Latencia del propio: 64 muestras (1,3 ms) con buffers de placa múltiplos de 64; 112 (2,3 ms)
  con AES67. Solo funciona a 48 kHz.
- El modelo entrenado no está en el repositorio, por la licencia de los datos. Se busca en
  `~/Library/Application Support/DSP AES67/defeedback.bin`, o donde diga `--defeedback-model`.
- Se midió solo en simulación: probarlo con el PA bajo y un limitador puesto.

## Panel propio y parámetros por pasos

- Los parámetros discretos (selectores, on/off, perillas con posiciones fijas) se muestran como
  botones o como perillas que saltan de posición en posición, nunca como slider continuo. El motor
  los detecta por lo que declara el plugin (`stepCount` en VST3; Indexed, Boolean o lista de
  nombres en AU) y, si no declara nada, probando el recorrido: si el texto muestra pocas
  posiciones distintas ("Off"/"On", "Bell"/"Shelf"), es discreto.
- Paneles propios por plugin, con la misma distribución que el original: por ahora **SSLChannel**
  (filtros, compresor, expander/gate, EQ de 4 bandas y salida). Cada control busca su parámetro
  por nombre; lo que no encuentra lugar aparece en "Otros", así no falta nada.
- Tocar el plugin sigue abriendo la interfaz original; el botón **Panel** de arriba lleva al panel
  propio (o a la lista, en "Todos los parámetros"). `--demo` trae "Demo SSLChannel" para probarlo.

## Latencia de cada plugin antes de insertarlo

En la lista de plugins, **Medir latencias** carga cada plugin una vez (en procesos aparte, así uno
roto no frena nada), anota la latencia que declara y la muestra al lado del nombre, en muestras y
ms. Es una referencia tomada a la frecuencia y el buffer actuales: el valor real puede cambiar con
el ajuste del plugin. Se guarda en `latencies.json` en la carpeta de soporte. Con muchos plugins
(Waves trae cientos) tarda varios minutos; el audio sigue funcionando mientras tanto.

## Estéreo desde un plugin

Manteniendo apretado un plugin (o clic derecho): **Mono → estéreo desde este plugin**. Los plugins
anteriores siguen en mono; ahí la señal se abre a L/R y ese plugin (por ejemplo una reverb) y los
siguientes trabajan en estéreo. Aparece la salida R. El botón ST pasa todo el canal a estéreo.

## Archivos de show

Arriba a la izquierda, **SHOW** muestra el show abierto (con • si tiene cambios sin guardar).

- **Guardar show** guarda todo con el nombre actual (la primera vez pide un nombre).
- Tocando el nombre se abre la lista: abrir un show, **Nuevo** (vacía todo), **Guardar como…**,
  **Descargar** (baja un archivo `.dspshow` para llevarlo a otra compu) y **Subir archivo…**.
- El show guarda canales (nombre, entrada, salidas, ST, mute, bypass, grupo de delay), cada plugin
  con su **estado completo** (lo mismo que guarda Logic: el ClassInfo de los AU y el estado del
  componente y del controlador en VST3, así que entra lo que se toca en la ventana del plugin),
  el slot de afinación, la tonalidad y las escenas.
- Los shows quedan en `~/Library/Application Support/DSP AES67/shows/` (en Linux
  `~/.config/dsp-aes67/shows/`); se puede cambiar con `--shows-dir`.
- Aparte, el estado actual se sigue guardando solo en `mixer.json` y se recupera al reiniciar.

## Próximas fases

5. Pruebas de horas sin clicks y medición de latencia real con la CL5.
6. Asignar controles MIDI.
7. Canales con entrada estéreo (dos entradas L/R).
