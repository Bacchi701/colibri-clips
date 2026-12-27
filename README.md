<img src="res/app.svg" width="72" alt="">

# Colibrí

Guarda lo que acaba de pasar en tu pantalla con una tecla. Para Windows 10 (1809 o posterior) y Windows 11, y pensado para gastar lo mínimo: un solo `.exe`, sin instalador, sin ventanas ni procesos extra.

## Uso

1. Descarga `Colibri.exe` desde [Releases](../../releases/latest) y ábrelo. Aparece un icono junto al reloj.
2. Pulsa **F8** cuando pase algo que quieras guardar. Un sonido confirma que el clip está listo.
3. El clip queda en `Vídeos\clips Colibri`, en MP4.

Haz clic en el icono para cambiar la **duración** (10, 15, 30 o 45 segundos; 1, 2 o 5 minutos), la **tecla**, la pantalla que se graba si tienes varias, o que se inicie con Windows.

El programa no está firmado, así que Windows puede mostrar un aviso la primera vez: «Más información» → «Ejecutar de todas formas».

## Por qué gasta tan poco

- **La GPU hace el trabajo.** La imagen se captura, se escala y se comprime sin pasar por la CPU, con el codificador de vídeo que ya traen las tarjetas NVIDIA, AMD e Intel. Ese chip es independiente del que dibuja los juegos.
- **Pantalla quieta, trabajo casi nulo.** Solo se procesa lo que cambia. Con la imagen parada baja a un fotograma por segundo.
- **La duración no afecta al rendimiento.** Grabar cuesta lo mismo con 10 segundos que con 5 minutos. Hasta 1 minuto el vídeo ya comprimido se guarda en RAM (unos 140 MB como mucho). Con 2 y 5 minutos va a un archivo temporal en disco y la RAM no crece: se escriben unos 2 MB por segundo.
- **Guardar es copiar.** El búfer ya tiene el formato del MP4, así que no se vuelve a codificar nada, y se hace con prioridad mínima de CPU y disco.
- **No se inyecta en los juegos.** Usa la captura de pantalla de Windows y un atajo de teclado normal.

Medido en un i5-9400F con GTX 1650, grabando a 1080p60 una pantalla en movimiento:

| | Consumo |
|---|---|
| CPU | 0,5 a 1,1 % del total |
| GPU, motor 3D (el de los juegos) | 0,5 a 2,8 % |
| GPU, motor de vídeo | 9 a 18 % |
| RAM | unos 135 MB fijos con 2 y 5 minutos; entre 130 y 230 MB con duraciones más cortas |

La mayor parte de esa RAM es del controlador gráfico.

## Privacidad

Colibrí no se conecta a internet. Lo que graba se queda en la memoria o en `%LOCALAPPDATA%\Colibri\buffer.tmp`, que Windows borra al cerrar el programa, y solo se conserva si pulsas la tecla.

## Límites

- Graba el sonido del equipo, no el micrófono.
- El vídeo protegido (Netflix y similares) sale en negro: lo bloquea Windows.
- Con HDR activado los colores pueden verse lavados.
- El clip puede durar hasta 2 segundos más de lo elegido, porque empieza en un fotograma completo.

## Ajustes avanzados

En `%LOCALAPPDATA%\Colibri\colibri.ini`, con el programa cerrado:

| Clave | Por defecto | Qué hace |
|---|---|---|
| `AlturaMaxima` | 1080 | Resolución máxima del clip (480 a 2160) |
| `FPS` | 60 | Fotogramas por segundo (15 a 120) |
| `Mbps` | 0 | Calidad; 0 la calcula sola (unos 16 a 1080p60) |

## Compilar

Desde una consola de desarrollador de Visual Studio 2022 o posterior:

```
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

También compila desde Linux con MinGW-w64: añade `-DCMAKE_SYSTEM_NAME=Windows -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres`.

| Archivo | Qué hace |
|---|---|
| `src/main.cpp` | Icono, tecla, ajustes y guardado |
| `src/video.cpp` | Captura y compresión de vídeo |
| `src/audio.cpp` | Captura y compresión de audio |
| `src/ring.cpp` | Búfer con los últimos segundos |
| `src/mp4.cpp` | Escritura del MP4 |

`tests/run.sh` prueba el búfer y el MP4 en Linux. `tests/smoke.ps1` graba y guarda un clip real en Windows; en GitHub, donde no hay tarjeta gráfica, solo comprueba que el programa arranca. Ambas se ejecutan en cada cambio.
