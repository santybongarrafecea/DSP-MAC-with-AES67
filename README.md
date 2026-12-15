# DSP para Mac con AES67

Host de plugins (Waves y otros) para FOH que recibe y envía audio a consolas Dante
(Yamaha CL5, Allen & Heath dLive) en modo AES67, sin placas externas: solo la
Ethernet de la Mac.

El diseño completo, las alternativas evaluadas y las estimaciones de latencia están en el
documento de arquitectura del proyecto.

## Estado: fase 1, reloj PTP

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

## Próximas fases

2. Recepción y envío RTP L24 de 8 canales por flujo (2 flujos por sentido para 16x16) y
   anuncios SAP, dentro del host.
3. Host de plugins VST3/AU y pruebas de horas sin clicks, con medición de latencia.
