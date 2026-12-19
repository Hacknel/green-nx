# Informe de hardening de release — green-nx

**Fecha:** 2026-12-19  
**Rama:** `cursor/release-hardening-c1a9`  
**SHA base:** `b02fea21122e49fee3f5e2d50b1423c5031d5de9`  
**SHA final:** `ebe8907ea74fc6d29674f4d1936dcf6d89b795c6`  
**NRO candidato:** `/workspace/green-nx.nro`  
**Tamaño del NRO:** 23 258 139 bytes  
**SHA-256 del NRO:** `202a5adbc48b15a929730d092f222c4dc9b53327d1fbaab332c0594afbbf52bc`

No se hizo push ni se abrió un PR. Las ramas de los PR #1, #2 y #4 no se modificaron.

Este informe no declara mejoras de latencia, FPS ni batería. Esas magnitudes no se midieron en una Switch física.

## 1. Resumen

Se aplicó una sola tanda de hardening sobre `b02fea2`:

- El jitter de video pide NACK solo para huecos de secuencia conocidos, reintenta un número limitado de veces y ya no entrega un access unit incompleto cuando vence el hold de 200 ms.
- El stream no arranca si fallan el decoder, NVDEC o el audio.
- En Switch, un applet sin memoria de aplicación muestra el aviso de title mode.
- Las covers decodificadas viven en una LRU de 8 MiB. Los archivos de la SD se conservan.
- El inbox de audio tiene un tope de 50 paquetes y descarta lo más viejo.
- El poll de device code sube el intervalo 5 s ante `slow_down`.
- El stream log redacta `ice-pwd`.
- Los redirects HTTP quedan limitados a HTTPS y a 5 saltos.
- El HUD de debug muestra perfil, techo pedido, región, drops, NACK y PLI. No muestra RTT.

Los valores por defecto de stream no cambiaron: Full, 60 FPS, bitrate del tier, Steady, H.264, hold 200 ms, prebuffer 80 ms, jitter de audio de 8 paquetes.

## 2. Archivos modificados

- `.github/workflows/build.yml`
- `Makefile.pc`
- `README.md`
- `src/core/auth.cpp`, `src/core/auth.hpp`
- `src/core/catalog.cpp`
- `src/core/http.cpp`
- `src/core/sdp_redact.hpp` (nuevo)
- `src/core/stream_profile.hpp` (nuevo)
- `src/switch/cover_id.hpp` (nuevo)
- `src/switch/covers.cpp`, `src/switch/covers.hpp`
- `src/switch/main.cpp`
- `src/switch/stream/audio_inbox.hpp` (nuevo)
- `src/switch/stream/audio_player.cpp`, `src/switch/stream/audio_player.hpp`
- `src/switch/stream/dk_video_renderer.cpp`, `src/switch/stream/dk_video_renderer.hpp`
- `src/switch/stream/engine.cpp`
- `src/switch/stream/video_jitter.cpp`, `src/switch/stream/video_jitter.hpp`
- `tests/host_tests.cpp`
- `RELEASE_HARDENING_REPORT.md` (nuevo)

`AUDIT_RELEASE_CANDIDATE.md` se conserva como documento de la fase anterior.

## 3. Hallazgos implementados

| ID | Cambio |
| --- | --- |
| VID-01 | NACK de huecos conocidos, reintento cada 40 ms, máximo 3 envíos por secuencia. No se inventan secuencias de una cola silenciosa. |
| VID-02 | Un hueco delantero o interno ya no se emite al vencer el hold. Se descarta el frame y se pide un IDR. |
| VID-03 | Se comprueban `video_.init`, NVDEC en Switch y `audio_.init`. Si fallan, se liberan recursos y no arrancan los hilos del stream. |
| MEM-01 | `appletGetAppletType()` permite `AppletType_Application` y `AppletType_SystemApplication`. Library, overlay y system applet muestran el aviso de title mode. |
| MEM-02 | LRU de texturas de covers con tope de 8 MiB. La expulsión ocurre en el hilo de UI después del present anterior. |
| AUD inbox | Tope de 50 paquetes, descarte del más viejo, contadores `overflow` y `discarded`. |
| OAuth | `slow_down` suma 5 s al intervalo y ese intervalo se mantiene. |
| SEC-01 | El README documenta que `tokens.json` guarda el refresh token en claro. |
| SEC-02 | `ice-pwd` se redacta antes de escribir el SDP en el log. |
| SEC-03 | Redirects solo HTTPS, máximo 5. No se activa unrestricted auth. |
| UI-01 | HUD de debug ampliado. Sigue siendo opcional. |
| P2 | Catálogo con parseo JSON sin excepción no controlada. IDs de cover restringidos antes de usarlos como nombre de archivo. Tope de 2 MiB por cover. Rotación de `library-log.txt` a 256 KiB. CI instala libopus para los tests de host. |

## 4. Hallazgos que no necesitaron modificación

- Hold de video de 200 ms, prebuffer de 80 ms, jitter de audio de 8 paquetes, servo y tope de PLC: se conservaron.
- Defaults Full / Balanced / Battery y región Automatic: se conservaron. Los tests comprueban los valores pedidos, no el resultado en el servidor.
- Logout ya borraba `tokens.json`. Los access tokens no se persisten.
- La espera de IDR ya estaba acotada por los watchdogs de 5 s y 15 s. No se cambiaron.
- El watchdog y el reconnect no se reescribieron.

## 5. Hallazgos descartados o no aplicables

- **CVE-2026-50713** (heap corruption DTLS, HIGH) no aplica a mbedTLS 3.4.0. El advisory oficial limita el fallo a 3.6.3–3.6.6. Además exige renegociación y `mbedtls_ssl_conf_dtls_badmac_limit()`. libpeer no llama a esa función.
- **Reenvío de Authorization a otro host:** Switch usa libcurl 7.69.1. Desde 7.58.0, libcurl no reenvía `Authorization` a otro host si `CURLOPT_UNRESTRICTED_AUTH` está apagado. No se trató como vulnerabilidad confirmada. El hardening de redirects se añadió igual.
- **Timeout de audio por reloj:** no se implementó. Un plazo en milisegundos sin medición podía ocultar paquetes todavía reordenables. Queda pendiente de logs de hardware.
- **RTT en el HUD:** no hay una medición válida en este stack. El HUD no muestra RTT.

## 6. Pendiente de hardware

- Latencia percibida, 60 FPS reales, underruns y PLC audible.
- Si xCloud respeta bitrate y 30 FPS de Balanced y Battery.
- Recuperación tras pérdida real de Wi-Fi o LAN.
- LRU de covers con una biblioteca grande.
- Arranque en applet mode y en title mode.
- Remote Play en la misma red.
- Sesión larga y ciclos start/stop.
- Región distinta de Automatic.

## 7. Seguridad

- Refresh token sigue en claro en la SD. No se añadió cifrado con clave embebida.
- `ice-pwd` ya no se escribe en `stream-log.txt`.
- Redirect HTTPS, máximo 5, sin unrestricted auth.
- mbedTLS 3.4.0 no se actualizó. HTTPS de Microsoft sigue usando el servicio SSL de la consola, no este mbedTLS.
- CVE-2026-50581 es LOW y afecta 3.4.0 en DTLS 1.2 solo si falla el cálculo EMS y ambos extremos son vulnerables. No es HIGH ni CRITICAL. No justificó un bump del pin en esta tanda.
- CVE-2022-35409 afecta servidores DTLS hasta 3.1.0. green-nx usa el rol cliente cuando el SDP remoto pide `setup:passive`/`actpass` según libpeer, y 3.4.0 queda fuera de ese advisory.

## 8. Streaming

- Frames completos siguen saliendo sin esperar el hold.
- Pérdida conocida: NACK inmediato y hasta dos reintentos, sin pasar de 3 envíos por secuencia.
- Hold vencido: el frame incompleto se tira y se pide IDR. No se entrega un P-frame posiblemente roto.
- El hold total sigue en 200 ms.

## 9. Memoria

- Covers: tope de 8 MiB de texturas. El número sale del grid visible (12 cards) más margen de navegación, con covers pedidas a `h=300`. No es una medición de Switch.
- Inbox de audio: 50 paquetes, un segundo a 20 ms. Si el decode se atrasa, se tira lo más viejo.
- Cover de más de 2 MiB se rechaza. Un JPEG `h=300` legítimo queda muy por debajo.
- No se puso tope al JSON del catálogo: no hay una medición del cuerpo real que permita un límite sin riesgo de cortar una respuesta válida.

## 10. Rendimiento

No se cambió el loop de input, las prioridades, `waitIdle`, CPU Boost ni los buffers de audio/video. No hay dato de CPU ni de batería.

## 11. Tests ejecutados

| Prueba | Resultado |
| --- | --- |
| `make -f Makefile.pc test CXX=g++` | `host tests passed` |
| Tests nuevos de video: frame completo, retransmisión, reintento NACK, pérdida irrecuperable, hueco inicial, expiración, padding, IDR, overflow, wrap de secuencia | incluidos en esa corrida, en verde |
| Tests nuevos de audio: reorden, hueco corto, hueco mayor de 8, PLC Opus, inbox saturado y recuperación | incluidos, en verde |
| OAuth `slow_down`, perfiles, redacción SDP, ids de cover | incluidos, en verde |
| `make -f Makefile.pc CXX=g++` | harness `build/pc/greennx` construido |
| `cppcheck` sobre core, jitter, covers y tests | sin warnings de warning/performance/portability. `json.hpp` produce un syntax error del propio cppcheck. |
| `g++ -Wall -Wextra` del harness y de los tests | sin errores |
| Build Switch `docker run ... devkitpro/devkita64 make` | `green-nx.nro` generado |
| CI remoto de GitHub | no ejecutado: esta fase no hizo push |

La nota de GCC sobre `std::pair` en `main.cpp` ya existía y no es un error.

## 12. Build de Switch

- Dependencias: `sudo bash deps/build-switch.sh` terminó con smoke test OK. libpeer, libsrtp, usrsctp y mbedTLS instalados en `deps/switch`.
- App: un build de `green-nx.nro` después del hardening.
- El NRO quedó propiedad de root porque el contenedor corrió como root. El archivo está en `/workspace/green-nx.nro`.

## 13. Riesgos residuales

- El NACK de cola silenciosa sigue sin poder inventar la secuencia perdida. Si no llega un paquete posterior, el hold vence y se pide IDR.
- El servidor puede ignorar el techo de bitrate o los 30 FPS.
- La LRU de 8 MiB y el tope del inbox no están medidos en consola.
- mbedTLS 3.4.0 sigue siendo antiguo. No hay un advisory HIGH/CRITICAL confirmado como aplicable a este camino DTLS, pero el pin sigue atado a libpeer.
- Title mode y NVDEC solo se pueden confirmar en hardware.
- Remote Play WAN sigue fuera de alcance.

## 14. Commit

Base: `b02fea21122e49fee3f5e2d50b1423c5031d5de9`  
Final: `ebe8907ea74fc6d29674f4d1936dcf6d89b795c6`

## 15. Diagnóstico de sesión e identidad del fork

**Fecha:** 2026-12-19  
**Rama:** `cursor/session-diagnostics-branding-c1a9`  
**Base:** `c4656821fd590cc1e3aa53fc2a38733cf6470773`  
**Commit de código:** `667b609464495357ebd2fd71e5804ae1630638eb`  
**Build embebido:** `667b6094`  
**NRO:** `/workspace/green-nx.nro`  
**Tamaño:** 23 307 291 bytes  
**SHA-256:** `860cafa0bd34d720286ac7585dced9bfae96f2b9fa8eed55c2301315e055be08`

### Causa del bloqueo

No identificada. En `ebe8907`, el texto `Requesting a session` se muestra justo antes de `POST /v5/sessions/cloud/play` (o `/home/play`). El código no demuestra un defecto determinista en ese punto: la petición puede fallar, agotar el tiempo de curl o devolver un cuerpo que el cliente no puede interpretar, y la pantalla anterior no distinguía esas causas. No se cambió el protocolo, los tiempos de espera ni el bypass de región.

La siguiente ejecución en la consola debe dejar en `debug-report.txt` si la petición de sesión empezó, el código HTTP, los tiempos de curl cuando existan, el error saneado del servicio y el estado de polling.

### Instrumentación

- Informe único `sdmc:/switch/green-nx/debug-report.txt`, creado al arrancar, tope aproximado de 256 KiB. El lanzamiento anterior queda en `debug-report-prev.txt`.
- Eventos de autenticación, preparación, creación de sesión, polling, ICE, DTLS/SCTP, canales, primer RTP, primer frame decodificado y primer frame presentado.
- Muestras cada 5 segundos durante la negociación y el streaming.
- La pantalla de conexión muestra etapa, intento o poll, y segundos transcurridos.
- Un error de escritura del informe no detiene la aplicación.

### Métricas disponibles

Video: paquetes, frames, decodificados, presentados, bitrate de la ventana, drops, NACK, PLI, esperas de IDR, profundidad de cola, tiempo de decode, tiempo de present, errores de decode.  
Audio: recibidos, perdidos, PLC, descartes, overflow del inbox, underruns, profundidad.  
Red: pérdida RTCP ya calculada para el HUD, bitrate recibido, estado ICE. No hay RTT ni jitter inventados.  
Sistema: memoria usada, total y pico del proceso; modo handheld/docked; batería al arrancar si `psm` responde. No hay uso de CPU/GPU ni temperatura.

### Protección de datos

El informe sanea tokens, cookies, códigos de dispositivo, `gsToken`, `a=ice-pwd`, direcciones IP y MAC. Los endpoints se registran sin query string y con el id de sesión sustituido. Los cuerpos HTTP se resumen con campos elegidos, no se vuelca el JSON completo.

### Identidad

El producto sigue llamándose green-nx. La versión base sigue siendo `v1.0.31pre2`. El build del fork es el SHA corto. La UI y el README dicen: Fork maintained by @Hacknel; Original project by @rmrf404. La licencia sigue siendo GPL-3.0. El autor del NACP es `rmrf404 / Hacknel`.

### Tests

| Prueba | Resultado |
| --- | --- |
| `make -f Makefile.pc test` | `host tests passed`, incluidos sanitización, tope del informe, rotación y fallo de escritura |
| Tests previos de OAuth, streaming, Teredo y SDP | en verde |
| `make -f Makefile.pc` | harness PC construido |
| Build Switch en `devkitpro/devkita64` | `green-nx.nro` generado con build `667b6094` |

No se ejecutó la aplicación en una Nintendo Switch física. El bloqueo de sesión no queda demostrado como resuelto.
