# Muse Gadget — firmware de Angel

Cambios de firmware para mi Muse Gadget (Waveshare ESP32-S3-Touch-AMOLED-1.75C, pantalla redonda de 466×466), sobre el SDK base de Muse Gadget (`facebookincubator/muse-gadget-sdk`).

Este repositorio contiene solo los archivos modificados respecto al SDK base, con sus rutas originales. Para compilar: clona el SDK base, copia estos archivos encima en las mismas rutas y compila la variante `muse-waveshare-s3-175c` con el sdkconfig `esp32/devices/sdkconfig.muse-tts-streaming`.

## Qué incluye

- **Voz hablada en streaming (TTS)**: decodificación MP3 por tramas exactas, cliente HTTP propio con TLS preconectado al tocar la pantalla, y marcas de tiempo de latencia (fin de grabación, petición TTS, primer byte, primer sonido).
- **Velocidad de voz ajustable**: 0.85 por defecto, rango 0.70–1.10, ajustable por serie sin reflashear y guardada en NVS. ElevenLabs como proveedor principal y Azure como plan B.
- **Pantalla X-Men**: logo negro a pantalla completa, inicia siempre en rojo; cada toque cambia a un color nuevo al azar de 8 (nunca el visible) que permanece al soltar; salir y reentrar regresa a rojo. Sin grabación ni sonido en esa pantalla.
- **Grabación por toque**: mantener el dedo sobre la cara para grabar (el botón superior de mi gadget está roto).
- **Radar Dragon Ball** (Retro CRT, rejilla de 25 px): código incluido, fuera del firmware actual porque corría lento en el dispositivo; queda la versión optimizada para decidir después.
- **Avatar oscuro** con cara enojada y mejillas rosas.

## Notas

- Ninguna llave de API vive en este código: la llave de ElevenLabs se guarda solo en los ajustes del gadget, por serie desde la computadora.
- Versión del firmware: `1.0.0+g10509d01`.
- Antes de flashear, haz siempre un respaldo completo de 33,554,432 bytes y verifica su tamaño.

## Licencia

Apache License 2.0, la misma del SDK base de Muse Gadget (`facebookincubator/muse-gadget-sdk`); el texto completo va en el archivo `LICENSE`. Los archivos de este repositorio son versiones modificadas de los del SDK base.
