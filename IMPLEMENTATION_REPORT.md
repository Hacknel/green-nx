# Informe de implementación — diagnóstico de rendimiento y lanzamiento

**Fecha:** 2026-12-19  
**Rama:** `cursor/perf-diagnostics-launch-918d`  
**Base:** `28568863a3d1bb2a4e787a906b9101050bad469c`  
**Commit de código:** `3598cd94d28f1747c3d5061609286bedc6b86276`  
**Build embebido:** `3598cd94`  
**NRO:** `/workspace/green-nx.nro`  
**Tamaño:** 23 315 483 bytes  
**SHA-256:** `5c96ebcdb9baa2646f24b2203e242b4d760fb27d44ecf3404a026334a84a976a`

Los archivos `error-log.txt` y `stream-log.txt` de la ejecución en Switch no estaban en este entorno. Los números de abajo son los que vinieron en el pedido, no una relectura de esos archivos.

No se afirma que la irregularidad visual, los underruns ni los fallos de otros títulos estén resueltos.

## Lo que ya funcionó

Control Ultimate Edition completó creación de sesión, provisioning, ICE, DTLS/SRTP, SCTP, handshake, deko3d, audio y video, a 1080p HQ, 60 FPS y 30 Mbps. Ese camino no se modificó.

## Pacing

En los 46 intervalos reportados:

- unos 45,5 frames nuevos presentados por segundo
- unas 13,4 repeticiones por segundo
- unos 11 frames omitidos por segundo
- fuente marcada como 60 FPS

45,5 + 13,4 se acerca a la cadencia de presentación de ~60 Hz. Eso es compatible con un presentador que sigue refrescando, mientras una parte de los frames decodificados no llega a mostrarse como frame nuevo. El log anterior no separaba frames recibidos de frames decodificados, así que no demuestra si el salto ocurrió antes de NVDEC, en el decode o entre decode y present.

El modo Steady no se cambió. Smooth no se activó por defecto. `waitIdle`, prioridades y cadencias quedan igual.

El informe nuevo registra, cada 5 segundos:

- frames recibidos, decodificados, presentados, repetidos y omitidos
- intervalo máximo entre paquetes de video y jitter de llegada calculado
- frames incompletos y pérdida RTCP ya usada por el HUD
- latencia de decode media y máxima, e intervalo máximo entre frames decodificados
- duración máxima del present

`DkVideoRenderer::render()` termina en `waitIdle()`, así que la duración del present incluye esa espera. No hay un contador GPU aparte.

## Socket UDP

`main.cpp` pide `udp_rx_buf_size = 512 KiB` al iniciar sockets. libpeer pide después `SO_RCVBUF` de 4 MiB y, si falla, registra `SO_RCVBUF failed. ignore` y sigue. El aviso anterior no incluía errno ni el tamaño efectivo, así que ese texto no demuestra que el socket se haya quedado sin buffer.

No se cambió ningún tamaño de buffer. El siguiente arranque registra si el init de 512 KiB entró o cayó al default, y libpeer registra tamaño pedido, errno y tamaño efectivo cuando `getsockopt` lo devuelve.

## Audio

El reporte indica 4 paquetes perdidos, 5 underruns, 0 errores de decode, buffer entre 0 y 252 ms, y servo en el tope de -2000 ppm. Con esos datos no se puede separar pérdida, ráfaga de llegada y retraso del hilo de decode.

No se cambió el prebuffer de 80 ms ni el servo. El informe ahora añade profundidad del inbox, profundidad del ring en el último underrun, hueco máximo del hilo de decode y hueco máximo de llegada de audio. Esas lecturas son atómicas y no bloquean el hilo de salida.

## DNS y TLS

El pedido indica fallos DNS, timeout HTTPS y validación TLS hacia `login.microsoftonline.com`. La verificación TLS sigue activa. Cada fallo HTTP del informe incluye host, endpoint sin parámetros, código curl, etapa DNS/conexión/TLS/transferencia, errno y resultado de verificación cuando curl lo entrega. También se registra el año del reloj de la consola y si cae entre 2024 y 2035. No se registra la dirección IP del peer.

Un fallo aislado de DNS o timeout queda distinguido de un `ssl_verify` distinto de cero. La causa de los errores de esa ejecución no se revalidó aquí.

## Lanzamiento por título

Control arrancó. Para otros títulos, cada intento registra nombre, title ID, tipo de oferta, región, calidad, derechos conocidos del catálogo, y el motor sigue registrando la petición, el HTTP, el error saneado, el parsing y el provisioning. No se volcó JSON completo. No se cambiaron las ofertas ni se añadió un bypass.

Sin el log del título que falló, no se puede decir si el origen fue derecho, disponibilidad, backend, catálogo o protocolo.

## Archivo único

La aplicación escribe `sdmc:/switch/green-nx/debug-report.txt` desde el arranque, con tope aproximado de 256 KiB y rotación a `debug-report-prev.txt`. Redacta tokens, `accessKey`, `clientAppInstallId`, cookies, SDP/ICE, IP y MAC.

## Branding

green-nx, Hacknel Fork, mantenido por @Hacknel, proyecto original de @rmrf404, versión upstream `v1.0.31pre2`, build `3598cd94`. GPL-3.0 se conserva.

## Tests

| Prueba | Resultado |
| --- | --- |
| `make -f Makefile.pc test` | `host tests passed` |
| `make -f Makefile.pc` | harness PC construido |
| Rebuild de libpeer con el parche de diagnóstico | `libpeer.a` instalado |
| Build Switch | `green-nx.nro` generado |

No hubo una nueva ejecución en Nintendo Switch.
