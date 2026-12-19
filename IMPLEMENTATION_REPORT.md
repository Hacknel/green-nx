# Informe de cambios — integridad H.264 y recuperación

**Fecha:** 2026-12-19  
**Rama:** `cursor/h264-stream-integrity-918d`  
**Versión del fork:** `v1.0.31pre4`  
**Base upstream:** `v1.0.31pre2`  
**Base de este cambio:** `v1.0.31pre3` (`475e2573`)  
**Commit de código:** `948b5804f3d586a5a5d81a637a84afa692d6816f`  
**Build embebido:** `948b580`  
**NRO:** `/workspace/green-nx.nro`  
**Tamaño:** 23 327 771 bytes  
**SHA-256:** `4d7e5cd8caf038d393180aaea0515426dd9aae25158170958601f27fb9b87847`

No se afirma 60 FPS estables. Este NRO no se ha vuelto a ejecutar en la Switch.

## Causa encontrada

La sesión de Assassin’s Creed Odyssey recibió RTP, decodificó y presentó durante más de seis minutos. NVDEC no fue el cuello: el decode medio siguió en 4–5 ms y el present en 2–5 ms.

Los mensajes de FFmpeg no demuestran que Xbox enviara data partitioning. El perfil pedido es Constrained Baseline `42e01f`, que no usa esa herramienta. FFmpeg imprime `Invalid NAL unit 0` y `data partitioning` cuando el primer byte de un NAL reconstruido es tipo 0, 2, 3 o 4. Eso ocurre si la access unit que llega al decoder está truncada o mal concatenada.

La reconstrucción anterior podía entregar unidades incompletas:

- Un FU-A con marker y sin bit de fin se emitía como NAL truncado.
- Un NAL simple seguido de una continuación FU-A sin start se concatenaba sin start code nuevo.
- Una STAP-A truncada emitía solo el primer NAL y descartaba el resto en silencio.
- Una STAP-A podía copiar un NAL tipo 0.
- Un marker que no estaba en el último paquete del timestamp emitía el prefijo y el paquete posterior se perdía como stale.

Esas unidades corruptas llegaban a FFmpeg. Después, los P-frames siguientes producían `Missing reference picture`. El gate de IDR solo se activaba por pérdida de paquetes, no por un error del decoder, así que la cadena predictiva seguía rota.

El hueco `decode_gap_max_ms=8748` coincide con el atasco de decode de 5 s, el reset del jitter y la espera de IDR. No es el tiempo de un decode.

## Correcciones

- Cada access unit se ordena por secuencia RTP, exige el marker en el último paquete y se valida antes de emitirse.
- FU-A exige start, continuaciones y end. STAP-A exige longitudes completas. Se rechazan NAL tipo 0, 2, 3 y 4, y cualquier unidad Annex-B inválida.
- Una unidad inválida se descarta y la recuperación espera un IDR. No se entrega un frame incompleto.
- Un frame corrupto del decoder no se presenta. El decoder se vacía, la cola de decode se limpia y no se mezclan access units anteriores con la recuperación.
- El reset por atasco de 5 s también limpia la cola y pide un IDR. Antes reiniciaba el jitter y dejaba unidades viejas en la cola.
- NACK sigue limitado a 3 intentos por secuencia, con 40 ms entre reintentos y hold de 200 ms. No se aumentaron buffers.

## Métricas

`packets`, `frames_rx`, `dropped`, `nacks` e `idr_waits` son acumulados de sesión. Un reset del jitter ya no los pone a cero mientras `decoded` y `presented` siguen subiendo.

- `*_gen`: contadores de la generación actual del jitter.
- `interval_*`: diferencia respecto de la muestra anterior.
- `requested_fps`: FPS pedidos a Xbox.
- `decode_fps`: frames decodificados en el intervalo.
- `present_fps`: frames únicos presentados en el intervalo.
- `cadence_fps`: cadencia inferida del espaciado de decode. No es el FPS pedido.
- `presented` / `unique_presented`: presents cuyo frame era distinto del anterior.
- `repeated`: presents del mismo frame.
- `dropped`: frames incompletos descartados por el jitter.

En el log de Odyssey, `src=30fps` apareció cuando el espaciado de decode cayó a unos 25–55 ms durante la pérdida y la recuperación. El detector exige 8 intervalos seguidos. Eso mide cadencia observada. El log también muestra un cambio de layout a 1280x720 después del atasco. Esta build no cambia el perfil ni asume que Xbox bajó de 60 FPS pedidos.

## Audio

No se cambió el prebuffer de 80 ms, el jitter de 8 paquetes, el ring ni la frecuencia de 48 kHz.

El servo apunta a 100 ms y se limita a ±2000 ppm, con 30 ppm por cada ms de error. En el log el ring estuvo a menudo entre 150 y 230 ms, por encima del objetivo, así que el ajuste llegó al tope negativo. Eso es el límite del servo, no una deriva distinta.

Los 226 paquetes de audio perdidos suben en los mismos intervalos en que el video pierde paquetes, el jitter llega a 70 ms y `loss_pct` llega a 85.1. El audio y el video comparten el mismo camino UDP. `discarded=0` en el debug report es el inbox. Los 3208 ms de `drop=` en `stream-log` son muestras recortadas del ring cuando la profundidad superó 300 ms durante esos cortes. No se identificó un defecto determinista distinto de esa pérdida compartida.

## Socket, memoria y sesión

libnx expone el tamaño del buffer UDP (`udp_rx_buf_size`) y no un contador de descartes RX del socket. `SO_RCVBUF` sigue fallando con errno 105 y el tamaño efectivo queda en 524288. No se aumentó el buffer.

Las pérdidas se distinguen así:

- socket: no hay contador de descartes RX en las APIs usadas.
- RTP: `loss_pct` sale de la fracción RTCP del intervalo.
- jitter: `dropped` e `invalid_au`.
- decoder: `nvdec_errors`.

`proc_pool_used` sale de `InfoType_UsedMemorySize`. En title mode ese pool se reserva al arrancar, por eso ronda 3.34 GB y no mide el heap. `heap_used` de unos 47–51 MB sale de `mallinfo()`.

`WaitingForResources` sigue el mismo polling. La pantalla muestra los segundos transcurridos. B cancela. El 403 `OfferingAccessDenied` de xgpuwebf2p sigue sin tratarse como fallo general de Cloud.

`stream-log.txt` redacta `accessKey`, `clientAppInstallId`, tokens, IP y UUID.

## Errores que siguen dependiendo de la red

Una pérdida que el NACK no recupera dentro de 200 ms sigue descartando el frame y esperando un IDR. El present Steady puede seguir repitiendo el último frame mientras no llega uno nuevo. La pérdida de audio y los underruns pueden repetirse si el camino UDP vuelve a cortarse. Nada de eso se atribuye aquí a un proveedor concreto.

## Pruebas

| Prueba | Resultado |
| --- | --- |
| `make -f Makefile.pc test` | `host tests passed` y `decoder reinit passed` |
| `make -f Makefile.pc` | harness PC construido |
| Build Switch | `green-nx.nro` generado, build `948b580` |
