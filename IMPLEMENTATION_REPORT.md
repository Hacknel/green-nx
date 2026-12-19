# Informe de cambios — corrección dirigida

**Fecha:** 2026-12-19  
**Rama:** `cursor/targeted-perf-correction-918d`  
**Versión del fork:** `v1.0.31pre3`  
**Base upstream:** `v1.0.31pre2`  
**Commit de código:** `475e2573bfba4689347e3e1024ee33cf14f11dce`  
**Build embebido:** `475e2573`  
**NRO:** `/workspace/green-nx.nro`  
**Tamaño:** 23 319 579 bytes  
**SHA-256:** `6fc8e483744e277bd37333e147883ef4433d66644769ccaef4c872feaaadc43e`

No se afirma que el present haya llegado a 60 FPS estables. Este build no se volvió a ejecutar en la Switch.

## Contadores

- `frames_rx`: access units que el jitter buffer entregó.
- `decoded`: llamadas a decode que devolvieron un frame.
- `presented`: presents cuyo `frame_seq` era distinto del anterior.
- `repeated`: presents que volvieron a mostrar el mismo `frame_seq`.
- `skipped`: saltos de `frame_seq` mayores que 1 entre dos presents nuevos.

En Broken Age, al final del tramo registrado, `presented + repeated` es 5345 en unos 89 s, cerca de 60 presents por segundo. `decoded` es 5355 y `presented` 4921. `skipped` 423 y `repeated` 424 van casi a la par.

En Control, `presented + repeated` también queda cerca de 60 por segundo. `decoded` sigue a `frames_rx`. La diferencia está entre el frame decodificado y el present nuevo.

## Pacing

NVDEC no es el cuello: decode medio 4–5 ms, máximo 7–8 ms, cola 0.

El present Steady toma el frame compartido más reciente en un reloj de 59,94 Hz. Si dos frames se decodifican dentro del mismo intervalo, el present muestra el último y el anterior cuenta como skipped. Un present posterior sin frame nuevo cuenta como repeated. Eso explica que skipped y repeated avancen juntos mientras la recepción y el decode siguen cerca de 60 FPS.

No se cambió Steady, Smooth, `waitIdle`, prioridades ni la cadencia. El informe no demuestra un defecto distinto de ese muestreo del frame más reciente.

## Intervalo de 382 ms

`decode_gap_max_ms` es el hueco máximo entre dos frames decodificados con éxito, no la duración de un decode.

En Control ese máximo pasó de 177 a 382 en la misma ventana de 5 s en la que `dropped` pasó a 1, los NACK subieron de 6 a 24, apareció un PLI y `idr_waits` pasó de 1 a 20. El decode máximo siguió en 7 ms. El hueco coincide con la espera de un IDR después de pérdida, no con NVDEC.

## Audio

El servo apunta a 100 ms y se limita a ±2000 ppm. En Control el buffer llegó a 234 ms y la media a 213–217 ms, por encima del objetivo, así que el ajuste bajó hasta el tope negativo para vaciar el ring. Después el buffer volvió a ~159 ms y el ajuste a -1434 ppm. No se cambió el prebuffer de 80 ms, el jitter de 8 paquetes, el PLC ni el servo.

Los underruns de Control fueron 2. El hueco máximo del hilo de decode de audio fue 7 ms. Eso no justifica cambiar el buffer.

## Memoria

`mem_used` y `mem_total` salían de `svcGetInfo` con `InfoType_UsedMemorySize` e `InfoType_TotalMemorySize`: memoria del proceso, no el heap. En title mode ese pool se reserva al arrancar, por eso 3 339 825 152 y 3 343 908 864 se mantuvieron fijos. La diferencia es de unos 4 MiB. Eso no demuestra agotamiento de RAM.

El informe ahora etiqueta esos valores como `proc_mem_*` y añade `heap_region` (`InfoType_HeapRegionSize`) y `heap_used`, `heap_free`, `heap_peak` desde `mallinfo()`.

## UDP

libpeer pidió 4 MiB, `setsockopt` devolvió errno 105 (`ENOBUFS`) y `getsockopt` dejó el tamaño efectivo en 524288, igual al init global de 512 KiB. El fallback global quedó activo. No se aumentó el buffer. El informe de esta sesión no trae un contador de descartes UDP del socket; `dropped=0` en Broken Age y `dropped=1` en Control son frames incompletos del jitter de video, no una medida del socket.

## Sesión

`WaitingForResources` con HTTP 200 es el estado de Xbox. El polling no se aceleró. La pantalla ahora dice que Xbox está asignando un servidor y que puede tardar varios minutos, con el poll y el tiempo transcurrido. B sigue cancelando.

Un 404 de `/cloud/active` se registra como ausencia de sesión activa.

Un 403 `OfferingAccessDenied` de xgpuwebf2p se registra aparte cuando xgpuweb sigue listo.

Los UUID de sesión en URLs de transporte se redactan.

## Tests

| Prueba | Resultado |
| --- | --- |
| `make -f Makefile.pc test` | `host tests passed`, incluida la redacción de UUID |
| `make -f Makefile.pc` | harness PC construido |
| Build Switch | `green-nx.nro` generado |

## Riesgos pendientes

- El present Steady puede seguir mostrando menos frames nuevos que los decodificados cuando la entrega llega a ráfagas. No se midió de nuevo en hardware.
- El hueco de 382 ms puede repetirse si se pierde un frame y hay que esperar un IDR.
- `mallinfo` describe el heap de newlib, no toda la memoria del proceso.
- No hay contador de descartes del socket UDP.
