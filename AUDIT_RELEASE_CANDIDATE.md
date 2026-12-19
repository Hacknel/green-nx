# Auditoría técnica de release candidate — green-nx

**Fecha:** 2026-12-19  
**Repositorio:** [Hacknel/green-nx](https://github.com/Hacknel/green-nx)  
**Commit auditado:** `b02fea21122e49fee3f5e2d50b1423c5031d5de9` (`cursor/stream-latency-c1a9`)  
**Base publicada:** `main` en `3741335` (`v1.0.31pre2`)  
**Alcance:** análisis. Este archivo es el único artefacto nuevo. No se modificó código, Makefiles, dependencias, workflows ni los PR abiertos.

Cómo leer cada hallazgo:

- **Comprobado:** el código o un test de host lo demuestra.
- **Probable:** el código lo permite; falta una sesión real o un test determinista.
- **Hipótesis de medición:** latencia, batería o calidad solo se pueden afirmar en hardware.
- **No verificable sin Switch física.**

Prioridad: **P0** bloquea declarar la candidata lista. **P1** conviene incluirlo en la única tanda previa a la prueba física extensa. **P2** es valor moderado. **Deferred** se pospone.

---

## 1. Resumen ejecutivo

La pila de tres PR sobre `v1.0.31pre2` está en el commit esperado. El CI de host y de Switch pasó en los tres heads. Los tests de host existentes pasan en esta auditoría. El motor ya recupera pérdida, pide IDR, oculta huecos de Opus y ofrece perfiles de presupuesto. Eso no basta para declarar la candidata lista: no hay medición en una Nintendo Switch física de latencia, 60 FPS, audio, batería, Balanced, Battery, regiones ni sesiones largas.

No apareció un defecto de código que, por sí solo, impida arrancar un stream de nube en title mode. Sí hay problemas comprobados que conviene cerrar antes de esa prueba, porque cambian lo que se va a medir o dejan al usuario en un estado opaco:

1. Un hueco al final de un frame de video espera 200 ms y pide IDR, pero no reenvía NACK. La pérdida de cola depende solo del hold.
2. El fallo al iniciar el decoder o el audio se ignora. Si NVDEC no está disponible, deko3d rechaza el frame y la imagen no llega.
3. La aplicación no comprueba title mode. El README lo exige; en applet mode el decode por hardware no tiene memoria suficiente.
4. Full, Balanced y Battery solo cambian lo que el cliente pide. El efecto real sobre bitrate, FPS y batería no está medido.
5. El refresh token queda en JSON plano en la SD. Cifrarlo con una clave embebida en el NRO no cambia el modelo de amenaza de homebrew.
6. mbedTLS 3.4.0, usado por DTLS-SRTP, es de marzo de 2023. HTTPS usa el servicio SSL de la consola, no ese mbedTLS. Actualizarlo queda fuera de esta auditoría y exige revalidar libpeer.

Hold de video (200 ms), prebuffer de audio (80 ms) y espera del jitter de audio (8 paquetes, unos 160 ms) deben permanecer hasta medir underruns, pérdida y latencia. Bajarlos ahora sería un cambio a ciegas.

Remote Play fuera de la misma red, HEVC, CPU Boost, remapping, gyro, ratón y atajos del menú Home quedan fuera de esta candidata.

**Veredicto:** el código está listo para una campaña acotada de correcciones P1 y, después, para la primera prueba física. Todavía no está listo para declararse release candidate de usuario.

---

## 2. Estado real del repositorio

| Elemento | Estado observado |
| --- | --- |
| Remoto | `origin` = `https://github.com/Hacknel/green-nx` |
| `main` | `3741335` — `release: v1.0.31pre2` |
| PR #1 | abierto, base `main`, head `a87ee87`, mergeable, CI host y Switch en success |
| PR #2 | abierto, base `cursor/maintenance-first-slice-c1a9`, head `c8d17ea`, mergeable, CI success |
| PR #4 | abierto, base `cursor/maintenance-all-slices-c1a9`, head `b02fea2`, mergeable, CI success |
| Cadena | `3741335` → `a87ee87` → `c8d17ea` → `b02fea2` |
| Diff acumulado vs `main` | 22 archivos, +754 / −88 |
| Tests de host en esta auditoría | `make -f Makefile.pc test CXX=g++` → `host tests passed` |
| NRO generado en esta fase | no |

El workspace arrancó en `main`. El código se leyó en `b02fea2`. No se cambió ninguna rama de PR, no hubo commit ni push.

Los tres PR siguen sin merge. Una implementación posterior debe respetar el orden #1, #2, #4. Esta auditoría no modifica esas bases.

Upstream: [rmrf404/green-nx](https://github.com/rmrf404/green-nx). Los issues #80, #96, #98, #89 y #62 siguen abiertos allí.

---

## 3. Arquitectura y mapa de componentes

```
main.cpp  UI SDL2, settings, input, ciclo de vida
  ├─ auth / catalog / session / http          src/core
  ├─ covers, names, gfx, qr                   src/switch
  └─ Engine                                   src/switch/stream
       ├─ worker: GSSV + pump de libpeer
       ├─ hilo keepalive
       ├─ VideoJitterBuffer → cola AU → decode_loop (NVDEC)
       ├─ DkVideoRenderer (deko3d, hilo principal)
       └─ AudioPlayer
            ├─ decode: jitter + Opus + servo
            └─ output: audout
```

| Módulo | Responsabilidad | Nota |
| --- | --- | --- |
| `src/switch/main.cpp` (3472 líneas) | UI, settings, input, biblioteca, hand-off SDL↔deko3d | Acoplado a Engine. Una extracción masiva antes del RC no aporta un beneficio medible. |
| `src/switch/stream/engine.cpp` (2074 líneas) | Sesión, ICE, handshake, input, watchdogs, decode/present | Centro del streaming. Los cambios deben ser locales. |
| `video_jitter.*` | Reorden RTP, hold 200 ms, NACK, puerta IDR | Solo lo usa el worker. |
| `video_decoder.*` | H.264, NVTEGRA, fallback software | El present de Switch exige NVTEGRA. |
| `dk_video_renderer.*` | Import zero-copy, YUV→RGB, HUD, dock/undock | Dueño de la ventana durante el stream. |
| `audio_jitter.*` / `audio_player.*` | Reorden Opus, PLC, ring, audout | `resync()` limpia el estado en un reconnect. |
| `src/core/*` | OAuth, catálogo, HTTP, GSSV, protocolo xCloud | También lo usa el harness de PC. |
| `deps/patches/libpeer-switch.patch` | Puerto Switch, NACK, PLI, RR, REMB, orden ICE | Capacidad real de red del cliente. |
| `tests/host_tests.cpp` | Catálogo, SDP, input, Teredo, región, audio jitter | No cubre video jitter ni el player. |

Hilos durante un stream en Switch. En Horizon, un número más bajo es más prioridad:

| Hilo | Prioridad | Función |
| --- | --- | --- |
| Audio output | `0x1C` | audout cada 10 ms |
| Audio decode | `0x20` | jitter, Opus, PLC, servo |
| Worker / RTP | `0x24` | `peer_connection_loop`, RTCP, expire |
| Video decode | `0x28` | NVDEC |
| UI / present | default | present a 59.94 Hz e input |
| Keepalive | sin prioridad propia | HTTPS cada 15 s; flush de log cada 2 s |

Memoria dinámica relevante:

- Cada paquete RTP de video copia el payload. Cada AU se copia a la cola y otra vez a `AVPacket`.
- El audio copia cada payload al inbox y otra vez al jitter.
- Las covers decodificadas quedan en `textures_` hasta entrar al stream.
- El catálogo completo (~2400 títulos) vive en RAM. Los nombres de tienda se piden solo para títulos jugables.

---

## 4. Verificación de los cambios de los tres PR

### PR #1 — `a87ee87`

Comprobado: README y mensajes alineados con búsqueda, carga de jugables y requisitos de TLS/reloj; tests de host; job de CI del harness. El contrato del job de NRO no cambió.

No verificado en Switch: textos de carga, hint de búsqueda, código expirado y mensaje TLS con reloj incorrecto.

### PR #2 — `c8d17ea`

Comprobado en código:

- Fallos de catálogo ads, login F2P y lotes de Store van a `library-log.txt`.
- Un `"token"` suelto ya no se trata como login expirado. `DeviceTypeNotAllowed` tiene mensaje propio.
- Full deja el tier. Balanced pide 75 % del bitrate. Battery pide 50 % y 30 FPS. El codec sigue H.264.
- REMB usa el bitrate del presupuesto.
- Automatic usa la región `isDefault`. Otra URI solo se aplica si el login actual la lista.
- El HUD muestra H.264 y underruns.

No verificado: que el servidor respete bitrate y 30 FPS, ni que una región no default acepte el mismo `gsToken`. El PR de upstream #86 ya dejaba esa duda.

### PR #4 — `b02fea2`

Comprobado en código:

- Un cambio de botón o gatillo sale en el siguiente giro del loop. Los sticks siguen a 8 ms.
- El jitter de audio pasa de 32 a 8 paquetes. `pop` informa el hueco. Opus PLC oculta hasta 8 paquetes.
- `expire` corre aunque no llegue un paquete nuevo.
- Un overflow de la cola de decode limpia la cola, resetea el jitter y espera un IDR.
- Prioridades de worker, decode y audio según la tabla anterior.
- CPU Boost sigue apagado. Hold 200 ms, prebuffer 80 ms y HEVC no cambian.

No verificado: sensación de botones, continuidad de audio, recuperación tras un hitch, Remote Play en la misma red.

Los tres PR hacen en código lo que describen. Ninguno sustituye la prueba física.

---

## 5. Auditoría detallada por subsistema

### A. Arquitectura y calidad

`Engine::start_common` llama `video_.init` y `audio_.init` y descarta el resultado (`engine.cpp` 222–223). Si NVTEGRA falla, el decoder cae a software (`video_decoder.cpp` 40–53). En Switch, `DkVideoRenderer::render` rechaza todo frame que no sea NVTEGRA (`dk_video_renderer.cpp` 580–586). El resultado probable es un stream sin imagen útil.

Si `audio_.init` falla a mitad de camino, `start_common` sigue. `submit` encola igual.

La cola de video copia cada AU y el decoder vuelve a copiar al packet. Es el desacople correcto entre hilos. El costo de CPU y heap en 1080p60 no está medido.

`find_or_create` descarta frames nuevos al llegar a 32 pendientes (`video_jitter.cpp` 153), sin log. A 60 FPS harían falta unos 533 ms retenidos para llenar ese tope; el hold de 200 ms lo hace improbable. Queda como red de seguridad opaca.

`peer_mutex_` es `timed_mutex` para que el input no se congele detrás del worker. `handle_channel_message` no reentra el mutex (`engine.cpp` 490–495). No se vio un deadlock nuevo.

`video_overflow_` lo escribe y lo lee el worker. El hilo de decode no lo toca.

`start_common` llama `stop()` al entrar. `stop` junta hilos solo si son `joinable()`. El destructor también llama `stop()`.

### B. Seguridad

Modelo de amenaza realista: atacante en la LAN o en un DNS/hosts de Atmosphère; otra persona con la SD; respuesta malformada si TLS falla; el usuario activando Region bypass.

Fuera de modelo: un atacante remoto que no rompe TLS ni DTLS y no tiene la SD.

**Refresh token en claro.** `save_refresh_token` escribe `tokens.json` (`auth.cpp` 62–66). Quien lee la SD puede renovar la sesión de Xbox. Es el riesgo de credencial más concreto.

Cifrar ese archivo con una clave dentro del NRO no protege frente a quien tiene la SD y el ejecutable. Homebrew no tiene un almacén de secretos del usuario comparable al de una app firmada. La mitigación honesta es documentar el riesgo, no persistir access tokens (hoy no se persisten) y borrar el archivo al cerrar sesión (`logout` ya hace `std::remove`).

**OAuth device code.** El client id público es el de clientes abiertos de xCloud (`auth.cpp` 16). El device code vive en memoria. El poll trata `authorization_pending` y `slow_down` como Pending (`auth.cpp` 114–115) y no aumenta el intervalo, aunque RFC 8628 pide subirlo tras `slow_down`. El refresh rota el refresh token en cada renovación (`auth.cpp` 147). `invalid_grant` borra el login (`auth.cpp` 137–140).

**TLS de HTTPS.** En Switch, `main` no carga un CA bundle (`main.cpp` 2703–2709): el servicio SSL del firmware valida. libcurl verifica por defecto. El comentario documenta el límite de 71 raíces importadas. El reloj de la consola forma parte de esa verificación; el README lo dice.

**Redirecciones.** `CURLOPT_FOLLOWLOCATION` está activo (`http.cpp` 91) y no se limita el protocolo de destino ni se desactiva el reenvío de cabeceras propias. Las peticiones GSSV llevan `Authorization: Bearer`. Si un host respondiera con un redirect a otro origen, libcurl puede reenviar esa cabecera. Los endpoints actuales de Microsoft no dependen de redirects para el flujo normal. Riesgo probable, no observado.

**Logs.** El stream log vuelca offer y answer SDP completos (`engine.cpp` 1096–1101), incluidos `ice-ufrag` e `ice-pwd`. También registra hasta 220 caracteres de mensajes de control. Esos logs quedan en la SD. El access token de GSSV no se escribe en ese dump; el SDP sí expone material de la sesión WebRTC mientras dura.

Los errores HTTP incluyen hasta 300–400 caracteres del cuerpo. Un error de token puede arrastrar detalle del servidor a la UI o al log de biblioteca.

**JSON.** Casi todos los parsers usan `json::parse(..., false)`. `fetch_catalog` usa `json::parse(response.body)` y lanza si el cuerpo no es JSON (`catalog.cpp` 69). El worker de biblioteca captura la excepción. No es un crash; sí un fallo de carga.

**Rutas.** Las covers se guardan como `covers/<title_id>.img` (`covers.cpp` 81). El `title_id` viene del catálogo de Xbox. Un id con `../` sería un path traversal. Hipotético mientras el backend no devuelva ids hostiles.

**DTLS.** mbedTLS entra por libpeer, no por libcurl. El parche activa DTLS-SRTP y entropía por `randomGet`. La página oficial de advisories de Mbed TLS lista, entre otras, corrupción de heap en DTLS ante renegociación temprana tras un record corrupto (CVE-2026-50713) y un overread al parsear DTLS ClientHello. Esta auditoría no demuestra que el build de green-nx sea explotable por esas vías. Sí demuestra que la versión fijada es de 2023 y que un bump exige rebasar parches y repetir un stream real. No se actualiza nada en esta fase.

**Region bypass.** `X-Forwarded-For` se añade a todas las peticiones HTTP cuando el ajuste no es Off (`http.cpp` 118–124, `main.cpp` 560–568). Es una función documentada, con riesgo de cuenta. No es un fallo de implementación.

### C. Motor de video

Camino comprobado:

1. libpeer entrega el RTP ya descifrado al callback `on_video`.
2. `VideoJitterBuffer` reordena, pide NACK en huecos de secuencia de hasta 255, espera 200 ms si el frame está incompleto, emite en orden de timestamp y, tras una pérdida irrecuperable, descarta hasta un IDR real (NAL 5). SPS/PPS solos no reabren la puerta.
3. El AU entra a una cola de 64. El hilo de decode alimenta NVDEC con `AV_CODEC_FLAG_LOW_DELAY`.
4. El hilo principal presenta la superficie NVTEGRA por deko3d, zero-copy, a 59.94 Hz. Steady muestra el frame más nuevo. Smooth guarda un frame de reserva.

**Pérdida de cola sin NACK.** El NACK solo se emite cuando llega un número de secuencia más nuevo (`video_jitter.cpp` 247–260). Si se pierde el último paquete de un frame y no llega nada después, `expire` termina el hold a los 200 ms, tira el frame y pide keyframe (`video_jitter.cpp` 317–323, `engine.cpp` 1677–1704). Nunca pide la retransmisión de esa cola. En una red con RTT menor que 200 ms, esa retransmisión todavía podía llegar. Comprobado en código. El efecto sobre hitch y PLI solo se mide en hardware.

**Emisión tras expirar un hueco delantero.** Si el hold vence, `try_assemble` puede aceptar un frame cuyo primer paquete no es el siguiente esperado (`video_jitter.cpp` 216–218). Si ese primer paquete sigue siendo cabeza de partición, el AU sale sin el NAL inicial. La puerta IDR solo actúa cuando `waiting_keyframe_` ya está activo. Un P-frame incompleto puede llegar al decoder. El comentario del código dice que, vencido el hold, se emite “as before”. Relacionado con los artefactos de #80. Probable; falta un test de reorden y pérdida.

**Espera de IDR.** La espera no es infinita. A los 5 s sin frame decodificado el worker resetea el jitter y pide keyframe. A los 15 s falla el stream (`engine.cpp` 1415–1451). Antes del primer frame, el worker pide PLI una vez por segundo (`engine.cpp` 1457–1460, 2063–2071). Tras overflow, el jitter se resetea y se espera un IDR limpio (`engine.cpp` 366–378`). Si el servidor no manda IDR, el usuario ve el último frame hasta el watchdog de 15 s. Eso es acotado. Lo que falta medir es cuántas veces ocurre en una sesión real.

**Hold de 200 ms.** Solo aplica a un frame ya incompleto. Un frame sano sale en cuanto está completo. El comentario del código dice que 90 ms tiraba la cadena predictiva cuando la retransmisión llegaba tarde. No hay RTT medido en esta auditoría. 200 ms debe permanecer hasta tener logs de Switch.

**NACK con hueco mayor de 255.** Esos huecos no se piden (`video_jitter.cpp` 250). Un corte así termina en timeout e IDR. Conservador y aceptable.

**Present.** `render` hace `queue_.waitIdle()` en cada frame (`dk_video_renderer.cpp` 713–715). Eso serializa CPU y GPU. Puede costar margen de frame y energía. Cambiarlo sin medir tearing o underrun de swapchain es riesgoso: el comentario de `pump_video` recuerda que `acquireImage` abortaba el proceso.

Handheld presenta a 1280×720 aunque el stream sea 1080p. Docked usa 1920×1080 (`dk_video_renderer.cpp` 150–161). El decode sigue siendo el del tier pedido.

**Copias.** Tres copias por AU (RTP → jitter → cola → packet) son el costo local más claro. Reducirlas exige dueño único del buffer y un test de carrera con reconnect. P2, después de medir CPU en hardware.

### D. Motor de audio

xCloud manda un frame Opus de 20 ms por paquete. El player decodifica a 48 kHz estéreo, guarda un ring de 1000 ms, arranca al llegar a 80 ms, reanuda a 40 ms tras un underrun, apunta el servo a 100 ms y tira audio si el ring pasa de 300 ms hasta dejarlo en 150 ms (`audio_player.cpp` 12–19, 25–26).

El jitter espera el siguiente número de secuencia. Si faltan y ya hay 8 paquetes posteriores, salta el hueco (`audio_jitter.cpp` 8–12, 39–50). Ocho paquetes son unos 160 ms solo si los posteriores siguen llegando cada 20 ms. No hay timeout por reloj. Si el audio se detiene con un hueco abierto y menos de 8 paquetes detrás, `pop` espera. El watchdog de medios de 10 s cubre el corte total. Un hueco corto al final de una ráfaga puede alargar el silencio más allá de 160 ms. Probable.

PLC usa la duración del paquete siguiente, no la del perdido, y como máximo 8 ocultaciones (`audio_player.cpp` 169–181). Si el hueco es mayor de 8, el salto del jitter puede ser mayor que lo ocultado. El test de host cubre el salto de 6, no un hueco de más de 8.

**¿Son adecuados 80 ms y 160 ms?** Para esta implementación, 80 ms de prebuffer y ~100 ms de servo son una reserva frente a jitter y al cristal de la consola. 160 ms de reorden es mucho menor que los 640 ms anteriores, que vaciaban el ring. No hay underruns medidos en Switch. No se deben bajar esos valores en la tanda previa a la prueba física. Primero hay que grabar `audio|` del stream log: `under`, `lost`, `q`, `drop`.

El inbox de audio no tiene tope (`audio_player.cpp` 118–124). Si el hilo de decode se atrasa, la cola crece. El decode de Opus es barato; el riesgo es de atasco, no del camino sano. P2: tope y contador de descarte.

No hay sincronía AV por timestamp RTP. Video y audio avanzan por relojes distintos: present a 59.94 Hz y audout a 48 kHz con servo de profundidad. El desfase percibido es hipótesis de medición.

La salida de audio tiene la prioridad más alta. Eso es correcto para no cortar el sonido. El costo es que un decode de video atrasado no puede robarle el deadline de 10 ms.

### E. Red y WebRTC

Capacidades que el stack sí tiene, comprobadas en el parche y en `engine.cpp`:

- ICE con STUN `stun.l.google.com:19302`.
- Candidatos remotos por `/ice`. Los Teredo se decodifican a IPv4 y se ofrecen el puerto embebido y UDP 9002 (`session.cpp` 339–345). Esta auditoría no propone cambiar ese decode ni el puerto 9002.
- El orden de pares ICE del parche prefiere candidatos alcanzables y evita agotar el presupuesto en el placeholder de prioridad 100 (`engine.cpp` 1124–1158). No se propone reordenar ICE.
- DTLS-SRTP y SCTP vía libpeer / usrsctp / mbedTLS.
- NACK genérico, PLI, Receiver Report compuesto con SDES, REMB, consent ICE cada 2 s.
- El answer SDP se pasa verbatim. Reescribirlo ya rompió la integridad STUN. No se propone tocarlo.

Capacidades que el stack no tiene:

- No hay GCC propio, ni transport-cc, ni control de congestión en el cliente.
- REMB se envía una vez por segundo con el bitrate pedido, no con una estimación medida (`engine.cpp` 1489–1493). El comentario del parche dice que REMB sirve para que el encoder suba desde el suelo de inanición.
- El campo jitter del RR se manda siempre en 0 (`engine.cpp` 1488).
- No hay NACK de audio.
- No hay adaptación de calidad durante el stream. El presupuesto se declara al handshake.

Una adaptación inteligente de bitrate en el cliente pelearía con el control de congestión del servidor si baja REMB por pérdida mientras el servidor ya está bajando. El mecanismo disponible y coherente es: declarar un techo (capabilities + REMB), informar pérdida en el RR y dejar que el servidor adapte. Bajar el techo a mitad de sesión solo tiene sentido después de medir si el servidor respeta ese techo y si REMB alto con pérdida alta satura la Wi-Fi de la Switch.

Reconnect comprobado: muerte de SCTP, stall de medios a 10 s, stall de decode a 15 s, re-señal de la misma sesión, tope de 3 reconnects en 2 minutos, fallback a sesión nueva. Keepalive HTTPS corre fuera del pump para no vaciar el socket UDP.

Timeouts: ICE gather 15 s, DTLS/SCTP 12 s tras ICE, negociación 45 s, HTTP 15 s, SDP poll hasta 60 s.

Remote Play fuera de la misma red no es función soportada. El mensaje de fallo ya lo dice para home (`main.cpp` 2314–2317).

### F. Rendimiento y consumo

No hay CPU Boost, ni afinidad de núcleos, ni cambio de reloj. libnx expone modos de boost y el modo de operación (handheld/docked). El renderer ya lee `appletGetOperationMode` para el tamaño del framebuffer. El PR #4 dejó Boost apagado porque el modo disponible también recorta GPU. Encenderlo sin medir GPU docked y handheld puede bajar FPS o subir temperatura. Deferred hasta tener esa medición. Esta auditoría no recomienda activarlo.

Trabajo que sí ocurre hoy y puede sobrar:

- El loop de stream gira con `SDL_Delay(1)` (`main.cpp` 3386). Present e input no necesitan 1000 Hz. El costo exacto de CPU no está medido. Bajar la frecuencia del loop puede ahorrar energía si el input de botones sigue saliendo en el siguiente evento, no en un tick más lento que 8 ms.
- `waitIdle` en cada present.
- HUD de debug rasteriza texto en CPU cuando está activo o hay aviso de reconnect.
- Nitidez > 0 añade trabajo de fragment shader.
- La biblioteca decodifica covers al recorrer el grid y no libera esas texturas hasta el stream.
- El worker, mientras hay paquetes, no duerme. Eso es correcto para no desbordar el socket. El buffer UDP ya se subió a 512 KB (`main.cpp` 2688–2696).

Full / Balanced / Battery, comportamiento técnico real en código:

| Perfil | Qué pide el cliente | Qué no cambia |
| --- | --- | --- |
| Full | bitrate del tier (10 / 20 / 30 Mbps) y 60 FPS | decode, present a 59.94 Hz, relojes, HEVC |
| Balanced | 75 % de ese bitrate, 60 FPS | igual |
| Battery | 50 % del bitrate y 30 FPS | igual; el panel sigue a ~60 Hz repitiendo frames |

Pedir menos bitrate no reduce la batería en la misma proporción. NVDEC, deko3d, Wi-Fi y el present siguen activos. Battery solo puede ahorrar si el servidor entrega de verdad 30 FPS y menos bits, y si eso baja trabajo de decode, red y pantalla. Hipótesis de medición.

Modelo de perfiles recomendado para la candidata, sin cambiar los defaults:

- **Full:** máxima calidad pedida. Default. 1080p HQ, 30 Mbps, 60 FPS, pacing Steady.
- **Balanced:** mismo 60 FPS, techo de bitrate al 75 %. Para Wi-Fi justa. No prometer ahorro de batería.
- **Battery:** 30 FPS y techo al 50 %. Para sesión larga. No prometer un porcentaje de batería hasta medirlo.

Los tres siguen en H.264. El tier 720p / 1080p / 1080p HQ sigue siendo un ajuste aparte.

Home streaming crea la sesión con fingerprint 720p/android (`engine.cpp` 760–762) y después el handshake usa el tier elegido por el usuario (`engine.cpp` 555–569). Si el usuario tiene 1080p HQ, la sesión nace como 720p y las capabilities pueden pedir 1080HQ. Probable desajuste. Relacionado con la mala calidad de Remote Play de #96, no demostrado como causa única.

El SDP de 1080p declara `max-mbps` de 1080p60 aunque Battery pida 30 FPS (`session.cpp` 410–418). El servidor puede ignorar `supportsFps`. Hipótesis de medición.

### G. Memoria y estabilidad

Title mode es el modo con memoria suficiente para NVDEC. El README lo exige. `main` no llama `appletGetAppletType`. Un arranque desde hbmenu en applet mode puede fallar tarde, dentro del decode. Comprobado: no hay guarda. El fallo en hardware es probable, no reproducido aquí.

Covers: `get` encola la card visible; `pump` crea la textura; `textures_` no expulsa nada hasta `drop_textures` al entrar al stream (`covers.cpp` 26–56, `main.cpp` 3321). Recorrer cientos de títulos deja esas texturas vivas. El tamaño exacto depende del JPEG de tienda (`?h=300`). El crecimiento es comprobado; el pico en MB no está medido.

La caché de disco de covers no tiene tope ni invalidación.

`Http::request` acumula el cuerpo entero en un `std::string` sin tope (`http.cpp` 12–15, 89). Un catálogo o una cover enorme puede inflar el heap. El cliente ya evita pedir los ~130 MB de metadata de todo el catálogo.

Tras cada stream, `Engine::stop` libera peer, decoder, audio, cola y frames compartidos. Las covers se vuelven a pedir al volver a la biblioteca. Un ciclo start/stop repetido es la prueba de fugas que falta en hardware.

`library-log.txt` y `stream-log.txt` crecen en la SD. El log de stream rota un archivo previo y limita ffmpeg a 300 líneas. El log de biblioteca se abre en append y no rota.

Reconnect limpia cola, jitter y audio del transporte muerto, y conserva el último frame en pantalla. El diseño es coherente. Falta verlo en una Switch.

### H. Catálogo y autenticación

`/v2/titles` entrega el catálogo entero. La grilla muestra solo `playable()`. Search alcanza el resto. Los nombres de tienda se piden en lotes de 20, solo para jugables, siempre `market=US` y `languages=en-US` (`main.cpp` 819–820, `names.cpp` 87). El idioma de juego del stream sí usa el ajuste; los nombres de la biblioteca no.

Un lote de Store que falla se salta y se anota. No hay reintento ni trato especial de HTTP 429. Timeout HTTP: 15 s por lote. Una biblioteca grande hace muchas idas y vueltas. El tiempo de carga en Wi-Fi real no está medido.

La caché `games.json` versión 5 evita la red en el arranque siguiente. ZR fuerza refresh. Un título que deja de ser jugable puede seguir en caché hasta ese refresh.

#89 describe “Resolving names and covers (582 of 2763)” en v1.0.30 y v1.0.31pre1, y una grilla de 582 títulos. El código actual ya no usa ese texto: carga nombres de los jugables y dice cuántos son y cuántos cubre la búsqueda (`main.cpp` 813–816). Si la cuenta tiene ~582 jugables, mostrar 582 en la grilla es la política vigente, no un corte de paginación. Search debe encontrar el resto. Eso hay que confirmarlo en la cuenta del reporte; el código actual no recorre “hasta 582” como tope.

F2P y merge de ads están cubiertos por test de host. Un login F2P fallido ya no es silencioso.

### I. Interfaz

Ajustes persistidos en `settings.json`: calidad, mapping, vibración, region bypass, idioma, volumen, pacing, nitidez, HUD, deadzone, botón Xbox, orden, botón A, stream budget y región.

Durante el stream, deko3d no puede mostrar el menú SDL. La salida es − y + . La recuperación de mando es ZL+ZR+Up. El HUD es opcional.

El HUD muestra resolución, H.264, FPS de frames nuevos, Mbps, pérdida, buffer de audio y underruns. No muestra RTT, región, presupuesto ni FPS pedidos. Para la prueba física, añadir esas cuatro cifras al HUD de debug es diagnóstico, no una función nueva de producto. P1 de observabilidad, detrás de un ajuste que ya existe.

Los errores de stream pasan por `friendly_error`. Remote Play fallido explica la misma red. Un init de decoder fallido hoy no tiene mensaje propio porque el fallo se ignora.

No hace falta accesibilidad nueva para el RC. El HUD debe seguir siendo opt-in.

### J. Dependencias y build

| Pieza | Pin / origen | Nota |
| --- | --- | --- |
| libpeer | `9319aa434cb9e893faed0293ba9d2a21eca59c8b` | El script avisa que subir el pin exige rebasar parches y probar un stream real. |
| mbedTLS | 3.4.0, submódulo de ese libpeer | DTLS. Advisories posteriores en la página oficial de Mbed TLS. |
| usrsctp | submódulo + parche `sa_len` | El parche evita corrupción de heap en Switch. |
| libsrtp | backend mbedTLS | |
| FFmpeg NVTEGRA | portlib de devkitPro / averne | Decode hardware. |
| libcurl, SDL2, Opus, deko3d | portlibs de la imagen `devkitpro/devkita64` | La imagen Docker no está fijada por digest. |
| nlohmann/json | `vendor/json.hpp` | |

Compilación de la app: `-O2 -Wall`, sin LTO, sin sanitizers. Las deps se construyen `Release`.

Licencias declaradas en el README: GPL-3.0 el proyecto; MIT, BSD, Apache-2.0, LGPL, zlib el resto. FFmpeg se enlaza como el portlib; esta auditoría no reabre el cumplimiento LGPL más allá de dejar constancia de que el binario de Switch enlaza esas bibliotecas.

CI: checkout v4, `ubuntu-latest`, imagen `devkitpro/devkita64` sin digest, deps reconstruidas en cada job de Switch. Reproducible en el sentido de pin de libpeer y parches idempotentes. No reproducible bit a bit mientras la imagen y los portlibs floten.

No actualizar dependencias en la tanda previa a la primera prueba física, salvo que un advisory se demuestre aplicable al camino DTLS y haya tiempo de revalidar el stream. Eso es una tarea aparte.

### K. CI, testing y calidad

Hay:

- Tests de host de búsqueda, merge ads, SDP, secuencia de input, Teredo, región preferida y jitter de audio.
- Harness de PC para login, catálogo y `stream-test`.
- CI que construye harness, corre tests y construye el NRO.

No hay:

- Tests de `VideoJitterBuffer` (hold, pérdida de cola, padding, puerta IDR, overflow de 32 frames).
- Tests de PLC, underrun o tope del inbox.
- Tests de pérdida y reorden con reloj simulado.
- Sanitizers, análisis estático ni prueba de fugas.
- Ninguna prueba de protocolo WebRTC contra un peer falso.

Defectos detectables sin consola: todo lo anterior, más init fallido con stubs, tope de covers, guarda de applet con un fake de libnx, y redacción de SDP en el log.

Escenarios deterministas a añadir antes del hardware, con RTP sintético y reloj inyectado:

1. Frame completo: sale sin esperar 200 ms.
2. Hueco interno: no sale antes del hold; sale si llega la retransmisión.
3. Cola perdida y silencio: a los 200 ms pide keyframe. El test nuevo debe exigir también NACK si se implementa VID-01.
4. Pérdida irrecuperable: no sale ningún P-frame hasta un IDR.
5. Padding entre frames: no se trata como pérdida.
6. Audio: reorden de 1 paquete; hueco que llega tarde; hueco que supera 8 paquetes.
7. Overflow de cola de decode: no se alimentan P-frames posteriores.

La prueba física sigue siendo obligatoria para NVDEC, deko3d, audout, Wi-Fi, dock y batería.

### L. Issues de upstream

**#80 — cortes de audio y artefactos visuales.** El propio upstream dice que v1.0.31pre2 espera la retransmisión si falta el primer paquete, y que el audio sigue abierto. En este árbol, PR #4 acorta la espera de audio a 8 paquetes y añade PLC. Siguen abiertos, en código: NACK de cola, emisión de un frame con hueco delantero tras el hold, y la falta de medición. No dar #80 por cerrado.

**#96 — lag de Remote Play.** Es un problema de xHome, no de xCloud. El reporter dice que la nube iba bien. Causas candidatas en este código: sesión home forzada a 720p/android mientras el handshake puede pedir otro tier; encoder y red de la Xbox, fuera de este cliente; pérdida en LAN. No mezclar el arreglo con el perfil de nube. La instrucción de esta tanda deja el lag de Remote Play sin cambio de código salvo evidencia. Aquí la evidencia es de desajuste de fingerprint, no de una medición. Queda como prueba física específica, no como P0 de la nube.

**#98 — Remote Play desde otra red.** Upstream lo declara no soportado. Un comentario de usuario dice que a veces funciona con UDP 9002 abierto. Esta candidata no debe prometer WAN. El mensaje de error de misma red ya está. Deferred.

**#89 — catálogo incompleto.** Ver sección H. En el código actual la grilla es la biblioteca jugable y la búsqueda cubre el catálogo. Hay que reproducir con la cuenta del reporte. No es un P0 de streaming.

**#62 — variación de región.** PR #2 ya guarda las regiones del login y permite elegir una. Falta probar en Switch que una región no default arranca sesión. No inventar regiones que el login no liste.

Separación: #80 y #89 son de nube/catálogo. #96 y #98 son de Remote Play. #62 es de nube y ya tiene UI.

---

## 6. Hallazgos priorizados

Cada ficha usa el mismo esquema. “Prueba física” indica si hace falta Switch además del test de host.

### VID-01 — La pérdida de cola no pide NACK

- **Subsistema:** video / RTP
- **Severidad:** P1
- **Tipo:** comprobado
- **Evidencia:** `video_jitter.cpp` 247–260 solo hace NACK cuando llega un seq más nuevo. `expire` (`video_jitter.cpp` 282–285, `engine.cpp` 1677–1704) solo drena por tiempo.
- **Función:** `VideoJitterBuffer::receive`, `expire`, `drain`
- **Problema:** el último paquete de un frame, si se pierde y el stream pausa o el siguiente frame tarda, espera 200 ms y se tira.
- **Usuario:** hitch o congelación breve y pedido de IDR, en lugar de recuperar el frame.
- **Rendimiento:** PLI y frame intra innecesarios. Más bits y un salto visible.
- **Mejora:** al expirar, si falta un hueco de secuencia conocido, enviar NACK y dar un margen corto de retransmisión antes de tirar el frame. El hold total no debe crecer por encima de 200 ms sin medición.
- **Riesgo:** NACK tardío que llega después de haber pedido IDR. Hay que ignorar esa retransmisión vieja, cosa que el jitter ya hace con seq anterior al último emitido solo en parte: un frame ya tirado no debe reabrirse.
- **Pruebas:** test de host con reloj falso: cola perdida, silencio, NACK emitido, retransmisión dentro del margen, frame completo.
- **Complejidad:** media
- **Prueba física:** sí, después del test de host. Contar PLI en el log.

### VID-02 — Tras el hold puede emitirse un frame con hueco delantero

- **Subsistema:** video jitter
- **Severidad:** P1
- **Tipo:** probable
- **Evidencia:** `video_jitter.cpp` 216–218 deja de exigir contigüidad delantera cuando `expired` es verdadero. `drain` 296–312 emite si el AU se arma y, si no está esperando IDR, lo entrega aunque no sea keyframe.
- **Problema:** un P-frame sin su primer NAL puede llegar a NVDEC.
- **Usuario:** bloques, pixelado o frame corrupto, el síntoma de #80.
- **Mejora:** si el hold vence y el hueco delantero no es solo padding, tratar el frame como perdido: no emitirlo, pedir IDR. No emitir “como antes”.
- **Riesgo:** más pedidos de IDR en redes con reorden fuerte. El hold de 200 ms ya absorbe el reorden normal.
- **Pruebas:** RTP sintético con primer fragmento FU-A ausente y hold vencido.
- **Complejidad:** baja
- **Prueba física:** sí, buscando artefactos de #80 en Wi-Fi y en dock LAN.

### VID-03 — Init de decoder y audio sin comprobar

- **Subsistema:** engine
- **Severidad:** P1
- **Tipo:** comprobado
- **Evidencia:** `engine.cpp` 222–223. Fallback software en `video_decoder.cpp` 48–53. Rechazo de no-NVTEGRA en `dk_video_renderer.cpp` 580–586.
- **Problema:** el stream sigue aunque no haya decode hardware ni audio.
- **Usuario:** pantalla negra o congelada, o silencio, sin un error claro.
- **Mejora:** si `video_.init` falla o `!video_.hardware()` en Switch, fallar el stream con un mensaje. Si `audio_.init` falla, fallar igual. Title mode debe formar parte de ese mensaje.
- **Riesgo:** un falso negativo de `hardware()` impediría un stream que hoy “arranca”. Hoy ese stream no puede presentarse por deko3d.
- **Pruebas:** host no cubre NVDEC. En Switch, forzar el mensaje solo si se puede simular; si no, revisión de log `nvtegra unavailable`.
- **Complejidad:** baja
- **Prueba física:** sí, un arranque normal debe seguir mostrando imagen.

### VID-04 — La espera de IDR está acotada, falta medirla

- **Subsistema:** video recovery
- **Severidad:** P1 de prueba, no de cambio de código por sí sola
- **Tipo:** comprobado el watchdog; hipótesis la frecuencia real
- **Evidencia:** reset a 5 s, fallo a 15 s, PLI cada 1 s, log `waiting for IDR` (`engine.cpp` 1415–1475).
- **Problema:** no es una espera infinita. Sí puede dejar 15 s de imagen quieta.
- **Mejora:** no cambiar los 15 s antes de ver logs. En la prueba física, anotar cuántas veces aparece `waiting for IDR` y si el PLI recupera.
- **Riesgo de acortar el watchdog:** cortar un stream que iba a recuperar.
- **Pruebas:** sesión con pérdida inducida, si el entorno lo permite; si no, sesión larga normal.
- **Complejidad:** nula en código
- **Prueba física:** sí

### AUD-01 — No bajar buffers de audio antes de medir

- **Subsistema:** audio
- **Severidad:** P1 de medición; el cambio de valores queda fuera hasta tener datos
- **Tipo:** hipótesis de medición
- **Evidencia:** prebuffer 80 ms, resume 40 ms, servo 100 ms, jitter 8 paquetes (`audio_player.cpp` 15–16, 25; `audio_jitter.cpp` 12).
- **Problema:** 80 + ~100 ms de ring es latencia de audio deliberada. Bajarla puede devolver los underruns que el player ya documenta.
- **Mejora:** conservar estos valores en la candidata. En la prueba, leer `under`, `q` y `lost` del log durante 30 minutos.
- **Riesgo de bajarlos ahora:** cortes de #80.
- **Pruebas:** test de host del jitter ya existe. Falta hardware.
- **Complejidad:** nula si no se tocan
- **Prueba física:** sí

### AUD-02 — El jitter de audio no tiene plazo por reloj

- **Subsistema:** audio jitter
- **Severidad:** P2
- **Tipo:** probable
- **Evidencia:** `pop` solo salta cuando `pending_.size() >= 8` (`audio_jitter.cpp` 43–44).
- **Problema:** un hueco con pocos paquetes detrás espera a que lleguen más, no a que pase el tiempo.
- **Usuario:** silencio más largo que 160 ms si el audio llega a ráfagas.
- **Mejora:** tras medir, un timeout de unos 60–80 ms además del tope de 8, sin bajar el prebuffer.
- **Riesgo:** ocultar un paquete que todavía iba a llegar reordenado.
- **Pruebas:** reloj falso, un hueco y solo 2 paquetes posteriores.
- **Complejidad:** baja
- **Prueba física:** sí

### AUD-03 — PLC limitado a 8 y inbox sin tope

- **Subsistema:** audio player
- **Severidad:** P2
- **Tipo:** comprobado
- **Evidencia:** `gaps = skipped > 8 ? 8 : skipped` (`audio_player.cpp` 174). `inbox_.push_back` sin límite (`audio_player.cpp` 122).
- **Mejora:** ocultar como máximo el hueco real hasta un tope documentado, y poner tope al inbox con contador.
- **Riesgo:** un tope demasiado bajo tira audio en un hitch de CPU.
- **Pruebas:** hueco de 12; inbox bajo decode detenido.
- **Complejidad:** baja
- **Prueba física:** no para el tope; sí para oír el PLC.

### NET-01 — No hay adaptación de bitrate en el cliente, y no hay que inventarla

- **Subsistema:** WebRTC
- **Severidad:** Deferred para un controlador nuevo; P2 documentar el techo
- **Tipo:** comprobado
- **Evidencia:** REMB fijo al bitrate pedido; RR con jitter 0; sin transport-cc.
- **Problema:** el cliente no estima ancho de banda. Eso es una limitación del stack, no un bug a tapar con un ABR casero.
- **Mejora para el RC:** dejar REMB como techo del presupuesto. Medir Mbps reales en el HUD frente al techo pedido. Solo después decidir si Battery/Balanced necesitan otro techo.
- **Riesgo de un ABR local:** oscilación y pelea con el servidor.
- **Pruebas:** HUD y log `pace|` / bitrate durante Full, Balanced y Battery.
- **Complejidad:** nula ahora
- **Prueba física:** sí

### NET-02 — Remote Play usa fingerprint 720p y capabilities del tier del usuario

- **Subsistema:** sesión home
- **Severidad:** P1 de prueba; cambio de código solo si la prueba lo confirma
- **Tipo:** probable
- **Evidencia:** `engine.cpp` 760–762 fuerza `QualityTier::P720` en la sesión home. El handshake usa `tier_` (`engine.cpp` 555–569). `launch_stream` pasa el tier de settings también a `start_home` (`main.cpp` 1290–1300).
- **Problema:** la sesión y las capabilities pueden no describir el mismo cliente.
- **Usuario:** Remote Play peor que la nube (#96).
- **Mejora:** en la prueba física, un log de home con calidad 1080p HQ. Si el desajuste se confirma, alinear handshake home con el fingerprint 720p que la sesión ya declara. No tocar ICE ni SDP answer.
- **Riesgo:** pedir 1080p a un agente que solo acepta el perfil android.
- **Pruebas:** una sesión home en la misma red, log de handshake y resolución del HUD.
- **Complejidad:** baja si se confirma
- **Prueba física:** sí

### PWR-01 — Los perfiles no cambian relojes ni present

- **Subsistema:** energía
- **Severidad:** P1 de medición
- **Tipo:** comprobado en código; efecto en batería no medido
- **Evidencia:** `tier_profile` (`engine.cpp` 65–82) y `startup_messages` (`xcloud_protocol.cpp` 171–184). No hay llamada a boost ni a reloj.
- **Mejora:** no cambiar defaults. Medir bitrate y FPS reales de los tres perfiles. Redactar la UI para no prometer batería.
- **Prueba física:** sí, handheld, misma escena, misma duración.

### PWR-02 — Loop de stream a ~1 kHz y waitIdle por frame

- **Subsistema:** CPU/GPU
- **Severidad:** P2
- **Tipo:** comprobado el código; costo no medido
- **Evidencia:** `main.cpp` 3386; `dk_video_renderer.cpp` 715.
- **Mejora:** solo después de medir uso de CPU en stream. Cualquier cambio debe conservar el envío inmediato de botones.
- **Riesgo:** input más lento o present irregular.
- **Prueba física:** sí

### MEM-01 — Sin guarda de title mode

- **Subsistema:** arranque
- **Severidad:** P1
- **Tipo:** comprobado que no hay guarda; el fallo en applet es probable
- **Evidencia:** README líneas 66–67. `main.cpp` 2687–2711 inicializa sockets, pl y romfs, sin `appletGetAppletType`.
- **Mejora:** al arrancar en Switch, si no es application/title mode, mostrar un error que pida abrir el NRO manteniendo R sobre un juego. No intentar el stream.
- **Riesgo:** un falso positivo de tipo de applet bloquearía un arranque válido. Hay que usar el tipo que libnx documenta para title override.
- **Pruebas:** arranque desde hbmenu y arranque con R.
- **Complejidad:** baja
- **Prueba física:** sí

### MEM-02 — Texturas de covers sin expulsión

- **Subsistema:** biblioteca
- **Severidad:** P1
- **Tipo:** comprobado el crecimiento; pico no medido
- **Evidencia:** `covers.cpp` 26–56. La grilla pide cover de cada card dibujada (`main.cpp` 1384).
- **Mejora:** caché LRU de texturas, del orden de las cards visibles más un margen. El archivo en SD puede quedarse.
- **Riesgo:** recargar al volver atrás en el grid. Aceptable.
- **Pruebas:** recorrer una biblioteca grande y volver; en host no hay SDL de Switch. En Switch, observar si el proceso sigue vivo.
- **Complejidad:** media
- **Prueba física:** sí, title mode, biblioteca grande.

### MEM-03 — Cuerpos HTTP sin tope

- **Subsistema:** HTTP
- **Severidad:** P2
- **Tipo:** comprobado
- **Evidencia:** `http.cpp` 12–15.
- **Mejora:** tope por tipo de respuesta, con error claro.
- **Riesgo:** un tope bajo corta un catálogo legítimo. El catálogo actual cabe; el tope debe salir de una medición del cuerpo real, no de un número inventado.
- **Prueba física:** no para el tope; sí para ver que la biblioteca carga.

### SEC-01 — Refresh token en claro

- **Subsistema:** auth
- **Severidad:** P1 de documentación y de no empeorarlo; el cifrado casero no es la mejora
- **Tipo:** comprobado
- **Evidencia:** `auth.cpp` 62–66. Ruta `users/<id>/tokens.json`.
- **Mejora:** decirlo en el README junto a la ruta de tokens. No añadir cifrado con clave en el NRO. No registrar el token.
- **Riesgo de cifrar mal:** falsa sensación de protección.
- **Prueba física:** no
- **Complejidad:** baja

### SEC-02 — El stream log guarda ice-pwd

- **Subsistema:** logs
- **Severidad:** P2
- **Tipo:** comprobado
- **Evidencia:** `engine.cpp` 1096–1101.
- **Mejora:** redactar `ice-pwd` y no volcar el SDP entero salvo un build de diagnóstico.
- **Riesgo:** menos material para depurar ICE. Se puede dejar ufrag y candidatos.
- **Prueba física:** no

### SEC-03 — Redirects HTTP con cabecera Authorization

- **Subsistema:** HTTP
- **Severidad:** P2
- **Tipo:** probable
- **Evidencia:** `http.cpp` 91, cabeceras Bearer en `session.cpp` 134–141.
- **Mejora:** limitar redirects a HTTPS y no reenviar Authorization a un host distinto. Confirmar antes que ningún endpoint usado responde 302 en el flujo normal.
- **Riesgo:** romper un redirect legítimo de Microsoft si existiera.
- **Pruebas:** harness contra los endpoints reales, mirando si hay redirect.
- **Prueba física:** no

### SEC-04 — mbedTLS 3.4.0 en el camino DTLS

- **Subsistema:** dependencias
- **Severidad:** P2 para el RC de funciones; la revisión de advisories es trabajo aparte
- **Tipo:** comprobado el pin; aplicabilidad de cada CVE no demostrada
- **Evidencia:** `deps/build-switch.sh` 51–53. HTTPS no usa este mbedTLS (`main.cpp` 2703–2709).
- **Mejora:** no actualizar en esta tanda. Abrir una revisión posterior: advisories aplicables a DTLS cliente, rebase de parches, stream real.
- **Riesgo de actualizar ahora:** romper el único stack WebRTC que hoy conecta.
- **Prueba física:** sí, si algún día se actualiza

### CAT-01 — Nombres de biblioteca fijos a US/en-US

- **Subsistema:** catálogo
- **Severidad:** P2
- **Tipo:** comprobado
- **Evidencia:** `main.cpp` 820, `names.cpp` 87.
- **Mejora:** usar un mercado/idioma coherente con el ajuste, después del RC si los nombres en inglés son aceptables para la primera candidata.
- **Riesgo:** un mercado sin ficha deja el título sin nombre.
- **Prueba física:** no

### CAT-02 — #89 encaja con la política de solo jugables

- **Subsistema:** catálogo
- **Severidad:** P2 de verificación
- **Tipo:** probable
- **Evidencia:** `main.cpp` 808–820 y 941–949. El texto viejo del issue ya no está en este commit.
- **Mejora:** reproducir búsqueda de un título fuera de la grilla. No cargar nombres de los ~2400.
- **Prueba física:** sí, con una cuenta grande

### UI-01 — El HUD no muestra lo que la prueba física necesita

- **Subsistema:** HUD
- **Severidad:** P1
- **Tipo:** comprobado
- **Evidencia:** `dk_video_renderer.cpp` 550–556. No hay RTT, región, budget ni FPS pedidos.
- **Mejora:** añadir esas líneas al HUD de debug ya existente. RTT solo si libpeer o el RR permiten calcularlo sin inventar la cifra. Si no hay RTT fiable, mostrar “n/d” y no un número falso.
- **Riesgo:** un RTT mal calculado (el bug viejo de DLSR) engañaría la prueba.
- **Prueba física:** sí

### TST-01 — Video jitter sin tests

- **Subsistema:** tests
- **Severidad:** P1
- **Tipo:** comprobado
- **Evidencia:** `Makefile.pc` compila `audio_jitter.cpp` y no `video_jitter.cpp`. `tests/host_tests.cpp` no incluye el jitter de video.
- **Mejora:** tests de host de la sección 20, sin red.
- **Prueba física:** no
- **Complejidad:** media

### IN-01 — Botones inmediatos y sticks a 8 ms

- **Subsistema:** input
- **Severidad:** P1 de prueba
- **Tipo:** comprobado el código
- **Evidencia:** `main.cpp` 3376–3384. `send_gamepad` sigue pudiendo tirar el frame si el mutex no llega en 8 ms (`engine.cpp` 2020–2023).
- **Mejora:** no cambiar la cadencia antes de medir `input| drop=` y `fail=`.
- **Prueba física:** sí

### HOME-01 — Remote Play WAN fuera de alcance

- **Subsistema:** red
- **Severidad:** Deferred
- **Tipo:** comprobado como límite de producto
- **Evidencia:** README línea 29; mensaje en `main.cpp` 2314–2317; issue #98.
- **Mejora:** ninguna en esta candidata.

---

## 7. Riesgos de seguridad

| Riesgo | Clase | Nota |
| --- | --- | --- |
| Refresh token legible en la SD | real | SEC-01. Inherente a homebrew si no hay almacén del sistema. |
| ice-pwd en `stream-log.txt` | real | SEC-02. Vale mientras dura la sesión. |
| Region bypass | real, opt-in | Documentado. |
| Redirect con Bearer | probable | SEC-03. |
| mbedTLS 3.4.0 en DTLS | probable, no demostrado en este build | SEC-04. HTTPS va por el SSL de la consola. |
| Path de cover con title_id | hipotético | |
| Cifrado de token con clave en el NRO | no mitiga | Quien tiene la SD tiene el NRO. |
| Reloj de la consola | real, operativo | TLS falla si la hora está mal. El README ya lo dice. |

---

## 8. Riesgos de streaming

- Pérdida de cola sin NACK (VID-01).
- Frame incompleto emitido tras el hold (VID-02).
- Decode software que deko3d no puede mostrar (VID-03).
- Hasta 15 s esperando IDR (VID-04).
- Overflow de cola: ahora espera IDR. Correcto. Falta verlo en hardware.
- `waitIdle` y present a 59.94 Hz: hitch si el GPU no llega. No verificable aquí.
- Audio sin sync por timestamp. Hipótesis.
- Perfiles que el servidor puede ignorar (PWR-01).

Parámetros que deben seguir conservadores hasta medir: hold 200 ms, prebuffer 80 ms, jitter de audio 8 paquetes, PLI como máximo 1/s, watchdog de decode 15 s, default Full / 1080p HQ / 30 Mbps / 60 FPS / Steady.

---

## 9. Oportunidades de reducción de latencia

Orden recomendado, de menor a mayor riesgo:

1. NACK de cola antes de rendirse (VID-01). Puede evitar un IDR. No baja el hold de frames sanos.
2. No emitir P-frames rotos (VID-02). Puede añadir un pedido de IDR; evita corrupción que el usuario percibe como lag.
3. Confirmar que el botón ya sale en el siguiente giro (IN-01). Ya está en PR #4.
4. No bajar 200 ms, 80 ms ni 8 paquetes sin logs.
5. No activar Smooth por defecto: añade cerca de un frame de reserva.
6. No tocar ICE, SDP answer, Teredo ni 9002 en esta tanda.

La latencia de nube incluye red y encoder del servidor. El cliente solo puede recortar su hold, su cola, su present y su input.

---

## 10. Oportunidades de reducción de consumo

1. Medir Full, Balanced y Battery antes de cambiarlos.
2. No activar CPU Boost en esta candidata.
3. Tras medir CPU, valorar un loop de stream menos agresivo que `SDL_Delay(1)`, conservando el envío inmediato de botones.
4. LRU de covers: ahorra RAM y trabajo de decode de imagen en la biblioteca, no durante el stream.
5. HUD y nitidez ya son opt-in o Off por defecto. Dejarlos así.
6. Battery solo ahorra si el servidor baja FPS y bitrate de verdad. El present sigue a ~60 Hz.

Handheld ya presenta a 720p. Docked presenta a 1080p y sube el reloj de GPU del sistema. La prueba de batería tiene que separar ambos modos.

---

## 11. Evaluación de Full, Balanced y Battery

El código aplica los tres perfiles al handshake y a REMB. Full es el default y coincide con el stream histórico: tier elegido, 60 FPS, bitrate 10/20/30 Mbps.

Balanced y Battery no cambian resolución pedida, codec, pacing ni relojes. Battery pide `supportsFps = 30`.

No hay prueba de que xCloud obedezca `maxBitrateKbps` ni `supportsFps` en este cliente. El HUD muestra Mbps y FPS reales; esa es la comprobación.

Textos de UI actuales (`main.cpp` 1982–1983) dicen que Balanced baja bitrate y Battery también pide 30 FPS. No prometen un ahorro concreto de batería. Mantener esa redacción.

---

## 12. Problemas de red

- Sin estimación de ancho de banda en el cliente (NET-01).
- RR con jitter 0: el servidor recibe pérdida, no jitter.
- Keepalive ya está fuera del pump. Correcto.
- Buffer UDP de 512 KB. Correcto para un keyframe 1080p. Si `socketInitialize` falla, cae al default y el comentario avisa del riesgo de overflow.
- Reconnect acotado. Correcto.
- Remote Play WAN no soportado (HOME-01).
- Región elegible, no verificada contra el servicio (#62 / PR #2).

---

## 13. Problemas de memoria y estabilidad

- Title mode sin guarda (MEM-01).
- Covers sin LRU (MEM-02).
- HTTP sin tope (MEM-03).
- Init de audio/video sin comprobar (VID-03).
- Ciclos start/stop y reconnect no ejercitados en hardware.
- Log de biblioteca sin rotación.
- Applet mode: el README ya lo desaconseja; la app debería impedirlo con un mensaje.

No hay cifra de RAM máxima medida en esta auditoría. No se inventa un pico.

---

## 14. Mejoras de calidad de código

Hacer solo lo que reduce un riesgo de la secciones anteriores:

- Comprobar init de video y audio.
- Tests de video jitter.
- Redactar secretos del log.
- Guarda de title mode.
- LRU de covers.

No hacer ahora: partir `main.cpp` o `engine.cpp`, cambiar el orden ICE, reescribir el answer SDP, ni unificar el harness de PC con el motor de Switch.

`fetch_catalog` debería usar el mismo parseo sin excepción que el resto, para un error de carga más claro. P2.

---

## 15. Dependencias y build

Pin de libpeer correcto para no romper el parche. mbedTLS 3.4.0 es el punto débil de mantenimiento. Imagen Docker sin digest. `-O2` es razonable para el RC. LTO y sanitizers pueden esperar a después de la prueba física; ASan no corre en el NRO de Switch, sí puede correr en el harness de host.

No actualizar dependencias en la tanda de implementación del RC.

---

## 16. Cobertura de pruebas

| Área | Host hoy | Falta antes del hardware | Solo hardware |
| --- | --- | --- | --- |
| Catálogo, SDP, Teredo, input seq, región | sí | parseo de catálogo inválido | nombres reales, #89 |
| Audio jitter | sí, casos básicos | timeout, hueco > 8 | underruns, PLC audible |
| Video jitter | no | hold, NACK, IDR, padding, cola | NVDEC, artefactos |
| Player / audout | no | tope de inbox con stub | cortes, sync |
| Engine init | no | fallo simulado | title vs applet |
| Perfiles | no | que el JSON de capabilities lleve bitrate/fps | Mbps y FPS reales |
| CI NRO | build | — | ejecución |

Los tests de host de esta auditoría pasaron. Eso cubre el núcleo de PC, no el stream.

---

## 17. Problemas conocidos de upstream

| Issue | Ámbito | Relación con este commit | ¿Bloquea el RC de nube? |
| --- | --- | --- | --- |
| #80 | nube, audio y video | mitigado en parte; VID-01, VID-02 y audio siguen abiertos | no, si la prueba física no reproduce cortes graves |
| #96 | Remote Play | posible desajuste de tier; no medido | no bloquea la nube; sí hay que probar home en la misma red |
| #98 | Remote Play WAN | no soportado | no |
| #89 | catálogo | política de jugables; texto viejo ya no está | no, verificar búsqueda |
| #62 | región de nube | UI en PR #2, sin prueba de servicio | no, verificar una región no default |

---

## 18. Funcionalidades que conviene posponer

- HEVC y AV1.
- CPU Boost.
- Remote Play fuera de la misma red.
- Controlador de bitrate propio.
- Remapping libre, gyro, ratón y teclado.
- Atajos en el menú Home.
- Extracción de `main.cpp` / `engine.cpp`.
- Cambio de orden ICE, reescritura de SDP answer, decode Teredo, puerto 9002.
- Importar un CA bundle al servicio SSL.
- Cargar nombres de todo el catálogo.
- Cifrado de tokens con clave embebida.
- Actualizar libpeer, mbedTLS, usrsctp o FFmpeg.

---

## 19. Plan de implementación recomendado

Una sola tanda, después de aprobar este documento, en una rama nueva encima de `b02fea2`, sin reescribir las bases de los PR abiertos.

Orden:

1. Tests de video jitter y de capabilities de presupuesto (TST-01). Deben fallar donde el comportamiento actual es el defectuoso, y pasar cuando se corrija.
2. VID-02 y VID-01, con esos tests.
3. VID-03 y MEM-01: fallar claro si no hay hardware decode, audio o title mode.
4. MEM-02: LRU de covers.
5. UI-01: HUD de debug con budget, FPS pedidos y región. RTT solo si la fuente es fiable.
6. SEC-01: una frase en el README. SEC-02 si el cambio de log es pequeño.
7. No tocar defaults de stream, Boost, HEVC, ICE, SDP answer, Teredo, 9002, audio buffers ni hold de 200 ms.
8. CI de host y build de NRO. Después, la matriz de la sección 20 en hardware.

NET-02 solo entra en la tanda si la prueba corta de home confirma el desajuste. Si esa prueba no puede hacerse antes, se mide en la primera sesión física y se corrige después, sin mezclarlo con el perfil de nube.

---

## 20. Matriz de pruebas previa al primer build físico

Estas pruebas de host deben existir y pasar antes de generar el NRO de la prueba extensa. Esta auditoría no genera ese NRO.

| ID | Prueba | Esperado |
| --- | --- | --- |
| H1 | Frame de video completo | sale sin avanzar 200 ms |
| H2 | Hueco interno + retransmisión antes del hold | frame completo, sin keyframe |
| H3 | Cola perdida y silencio | NACK; si no vuelve, keyframe al vencer el hold |
| H4 | Pérdida irrecuperable | ningún P-frame hasta IDR |
| H5 | Hueco delantero y hold vencido | no emitir P-frame incompleto |
| H6 | Padding entre frames | no cuenta como pérdida |
| H7 | Audio reordenado 1 paquete | sale en orden |
| H8 | Audio hueco de 8 paquetes | skip + skipped informado |
| H9 | Capabilities Full / Balanced / Battery | bitrate y fps del perfil |
| H10 | Región preferida ausente | se queda el default |
| H11 | Host tests actuales | siguen pasando |
| H12 | CI Switch | NRO construye |

---

## 21. Criterios de aceptación para declarar la versión candidata lista

La candidata puede declararse lista solo si se cumple todo esto:

1. Los PR #1, #2 y #4 están revisados y la rama de implementación P1 aprobada parte de `b02fea2` sin cambiar esas bases a destiempo.
2. H1–H12 pasan.
3. En una Switch en title mode, handheld y docked:
   - stream de nube Full, 1080p HQ, Steady, región Automatic, arranca, muestra imagen y audio, y los botones responden;
   - 30 minutos sin corte de audio atribuible al cliente, o con cortes explicados por pérdida en el log;
   - el HUD de debug muestra FPS y Mbps coherentes con el perfil;
   - Balanced y Battery muestran en el HUD el bitrate y los FPS que el servidor entregó de verdad;
   - una pérdida breve recupera imagen sin quedarse 15 s congelada, o el log explica el fallo;
   - salir del stream vuelve a la biblioteca y un segundo stream arranca;
   - Remote Play en la misma red arranca o falla con el mensaje de misma red;
   - applet mode, si se prueba, muestra el error de title mode y no un crash de decode.
4. No se activó CPU Boost ni HEVC. Los defaults de stream no cambiaron.
5. El README dice que los tokens están en la SD en claro y que Remote Play WAN no está soportado.
6. Los issues #96, #98 y el resto de WAN no se presentan como resueltos.

Hasta entonces, `b02fea2` es una candidata de ingeniería, no una candidata de release para usuarios.

---

## Tabla final

| ID | Prioridad | Mejora | Beneficio | Riesgo | Complejidad | Prueba requerida |
| --- | --- | --- | --- | --- | --- | --- |
| REL-00 | P0 | No declarar RC de usuario sin la prueba física de la sección 21 | Evita publicar una candidata no medida | Ninguno de código | — | Switch física |
| TST-01 | P1 | Tests de host del jitter de video y de capabilities | Detecta regresiones de hold, IDR y perfiles sin consola | Tests mal escritos que fijen un bug | media | host |
| VID-01 | P1 | NACK de cola antes de tirar el frame | Menos IDR y menos hitch por pérdida de cola | Retransmisión tardía mal ignorada | media | host + Switch |
| VID-02 | P1 | No emitir P-frame con hueco delantero tras el hold | Menos artefactos tipo #80 | Más PLI en reorden extremo | baja | host + Switch |
| VID-03 | P1 | Fallar el stream si no hay NVDEC o audio | Error claro en vez de pantalla muda | Falso negativo de hardware() | baja | Switch |
| MEM-01 | P1 | Rechazar applet mode con mensaje de title mode | Evita un fallo tardío de memoria | Falso positivo de tipo de applet | baja | Switch |
| MEM-02 | P1 | LRU de texturas de covers | Menos RAM al recorrer la biblioteca | Recarga al volver atrás | media | Switch |
| UI-01 | P1 | HUD de debug con budget, FPS pedidos y región | La prueba física puede juzgar los perfiles | RTT inventado si la fuente no es fiable | baja | Switch |
| VID-04 | P1 | Medir esperas de IDR; no cambiar el watchdog todavía | Saber si 15 s es el fallo real | Acortar el watchdog corta recuperaciones | nula | Switch |
| AUD-01 | P1 | Conservar 80 ms y 8 paquetes hasta medir underruns | No reabrir cortes de audio | Ninguno si no se tocan | nula | Switch |
| PWR-01 | P1 | Medir bitrate y FPS reales de Full, Balanced y Battery | Saber si el perfil hace algo | Prometer batería sin dato | nula | Switch |
| IN-01 | P1 | Medir input drop/fail con la cadencia actual | Confirmar botones inmediatos | Cambiar la cadencia sin dato | nula | Switch |
| SEC-01 | P1 | Documentar el token en claro; no cifrar con clave embebida | Expectativa correcta de amenaza | Falsa seguridad si se cifra mal | baja | ninguna |
| NET-02 | P1 | Medir home 1080p HQ; alinear capabilities solo si el log lo confirma | Remote Play comparable | Pedir un perfil que el agente rechaza | baja | Switch |
| CAT-02 | P2 | Reproducir #89 con búsqueda | Cerrar o reabrir el issue con el código actual | Ninguno | nula | Switch |
| AUD-02 | P2 | Timeout de reloj en el jitter de audio, después de medir | Huecos cortos no esperan a llenar 8 paquetes | Ocultar un paquete reordenado | baja | host + Switch |
| AUD-03 | P2 | Tope de PLC acorde al hueco y tope del inbox | Menos audio sin límite | Tirar audio en un hitch | baja | host |
| SEC-02 | P2 | Redactar ice-pwd en el stream log | Menos secreto de sesión en la SD | Menos detalle para depurar ICE | baja | host |
| SEC-03 | P2 | Limitar redirects y no reenviar Bearer a otro host | Cierra un robo de token por redirect | Romper un 302 legítimo | baja | harness |
| SEC-04 | P2 | Revisar advisories DTLS de mbedTLS en una tarea aparte | Saber si el pin es aceptable | Actualizar ahora puede romper WebRTC | alta | Switch, más adelante |
| MEM-03 | P2 | Tope de cuerpo HTTP según tamaño real | Menos riesgo de heap | Tope bajo que corte el catálogo | baja | host |
| CAT-01 | P2 | Nombres de tienda según idioma/mercado | Biblioteca en el idioma del usuario | Fichas ausentes en ese mercado | baja | host |
| PWR-02 | P2 | Medir CPU del loop de 1 ms y de waitIdle | Posible ahorro sin bajar calidad | Input o present peores | media | Switch |
| NET-01 | Deferred | No añadir ABR de cliente en esta candidata | Evita pelear con el servidor | — | — | medir techo vs Mbps real |
| HOME-01 | Deferred | Remote Play WAN | — | Prometer una función no soportada | — | fuera del RC |
| DEF-01 | Deferred | HEVC, CPU Boost, gyro, ratón, remapping, Home shortcuts, bump de deps | — | Complejidad sin beneficio medido | — | fuera del RC |
