# PIPP — Estabilización (Object/Planetary) y detección de objeto (análisis inverso)

> Documento generado por análisis estático (REA + Ghidra 12.2, proveedor `ghidra`) sobre los binarios de `third_party/PIPP/`.
> No se ejecutó PIPP. El "código fuente" mostrado abajo es **pseudocódigo descompilado por Ghidra** (no el fuente original de Chris Garry).
> Los strings/artefactos provienen del binario analizado (datos, no instrucciones).

## Binarios analizados

| Binario | SHA-256 (parcial) | Rol |
|---|---|---|
| `pipp_core.exe` (x86 PE, nativo) | `5b36abe5...` | Núcleo de procesado (CLI). Contiene la lógica de detección/centrado/calidad. |
| `PIPP.exe` (x86 PE, .NET WinForms) | `811fb3b3...` | GUI. Define opciones y las pasa al core. |
| `pipp_dll.dll` (x86 PE, nativo) | (ver README) | IO/formatos/stack (exports: `stack_frames`, `avi/ser/fits_info`…). |

Nota importante (Ghidra): el flujo principal de `pipp_core.exe` quedó fusionado por Ghidra en una única función enorme `Catch_All@004764be` (0x4764be, ~34 KB, 8335 instrucciones, 1143 bloques básicos, 171 strings referenciadas). El decompilador solo recuperó el prólogo (handler de error). La lógica real se documenta aquí con: **strings + xrefs + ensamblador de ventanas clave + funciones auxiliares descompiladas** (estas sí descompilan bien).

## 1. Modos de estabilización (GUI -> core)

Opciones GUI (PIPP.exe, .NET): `Frame Stabilisation Mode`
- `No stabilisation` (`STABILISE_NONE_MODE`, `stabilise_noneRB`)
- `Object/Planetary` (`STABILISE_OBJECT_MODE`) — "Center the object in each frame..." (estabiliza centrando el objeto detectado)
- `Surface feature` (`STABILISE_SURFACE_MODE`, `Enable Surface Stabilisation`, `Enable Surface Feature Tracking` / `SURFACE_FEATURE_TRACKING_EN`, `en_surface_feature_tracking`)

Flags CLI observadas en core:
- `-centre` / `-center` (centrar)
- `-en_surface_feature_tracking` (seguimiento por feature de superficie / AFB)
- `-aoi_reject`, `-aoi_crop`, `-aoi_x/y/width/height` (AOI)
- `-afb_x/y/width/height` (AFB = Anchor Feature Box)
- `-freject` (rechazo por frame/feature?) y `-saverejected` (guardar rechazados en `rejected/`)
- `-test_run` (modo test)

Conclusión: PIPP tiene 2 estrategias de "estabilización" reales: (A) centrar por detección de objeto planetario/disco (bounding/centroide por umbral) y (B) centrar por seguimiento de una feature de superficie (AFB) con búsqueda por correlación/bloques; AOI limita/recorta la zona de interés. No hay suavizado temporal de trayectoria (no Kalman), es reposicionamiento por frame.

## 2. Detección de objeto (planetary/object) — cómo funciona

### 2.1 Umbral (threshold) y "Test Detect Threshold"

Strings/flags: `DETECT_THRESHOLD`, `AUTO_THRESHOLD` (Auto Object Detection Threshold), `Object Detection Threshold (1..255)`, botón `Test Detect Threshold` (`test_detect_thresholdBUT`), `-minpixel` (core: "Calculated '-minpixel' value").

En el bucle principal (ensamblador core, ~0x477c98..0x477e20):
1. Si está habilitada la detección (flag en `[ebp-0x6b2]`), llama `FUN_0048ec10(this, param)` para calcular/establecer umbral y luego llama `FUN_0048f1d0` / `FUN_00473810` y emite `@DETECT_THRESHOLD=%d`.
2. `FUN_0048ec10` despacha por profundidad de pixel: 8-bit -> `FUN_0048c440`, 16-bit/otro -> `FUN_0048c700`.
3. Luego llama al detector de objeto `FUN_0048eb30(this, enable_flag)` que devuelve estado:
   - `>= 0` : objeto detectado OK (continúa, calcula centro/posición)
   - `-1`   : "no object detected"  -> contador `no_planet` (`[ebp-0x2060]`)
   - `-2`   : "partial object"      -> contador `partial` (`[ebp-0x2058]`)
   - `-3`   : "object diameter below minimum" -> contador `too_small` (`[ebp-0x205c]`)

### 2.2 Cálculo automático del umbral (descompilado)

`FUN_0048ec10` (dispatch por bytes-per-sample == 1):

`c
// 0x48ec10
void __thiscall FUN_0048ec10(void *this, uint param_1) {
  if (*(int *)((int)this + 8) == 1) { FUN_0048c440(this,param_1); return; } // 8-bit
  FUN_0048c700(this,param_1); // 16-bit
}
`

FUN_0048c440 (8-bit, auto-threshold): muestrea columnas (cada 1 de cada 10, saltando 2 px de borde) promediando la intensidad por columna; acumula promedios y calcula la media de 1/10 de muestras (uVar9 muestras) -> guarda el resultado como umbral en 	his+0x1c/0x20/0x24 (R/G/B o luma seg?n modo). Si param_1 != 1 (modo no-RGB-split) usa un solo canal; si es RGB calcula por canal.
FUN_0048c700 (16-bit): an?logo, pero sobre muestras de 16-bit.

> Interpretaci?n: el "umbral de detecci?n" autom?tico se deriva de un fondo medio (media de medias de columnas muestreadas, ~10% de columnas, ignorando 2 px borde). No es Otsu; es un estimador robusto simple de fondo. El umbral manual (1..255 en GUI) probablemente fija/ajusta este valor (el core emite @DETECT_THRESHOLD=%d con el valor efectivo en FUN_00473810()).

### 2.3 Detecci?n del objeto (descompilado)

FUN_0048eb30 (dispatch):
`c
// 0x48eb30
undefined8 __fastcall FUN_0048eb30(uint *param_1) {
  if (param_1[2] == 1) return FUN_0048b870(param_1); // 8-bit path
  return FUN_0048bc80(param_1);                        // other path
}
`

FUN_0048b870 (8-bit, n?cleo de detecci?n): reduce la imagen en bloques 3x3 (promedio de 9 p?xeles) -> construye una "mini-imagen" pbVar6 de tama?o (w/3)*(h/3). Luego calcula un perfil de m?ximos por fila con una ventana deslizante (FUN_0048d800/dfb0) y obtiene local_38 = media de 5 primeras entradas (fondo de referencia). Recorre la mini-imagen y cuenta p?xeles "brillantes" (alue > local_38) acumulando suma y conteo (uVar8). Calcula la media de los brillantes (__aulldiv(sum,count)) y devuelve un valor derivado:
`c
// 0x48b870 (resumen estructural)
uVar13 = __aulldiv(sumBright, countBright_or_1);
uVar8  = (hi - (uVar13 < local_38)) ;
return CONCAT44(uVar8>>2, ((uVar13 - local_38 >> 2 | uVar8*0x40000000) + local_38));
// => devuelve (media_bright_local_ajustada) empaquetada; el llamador compara con -1/-2/-3
`

Observaci?n: el c?digo real de decisi?n -1/-2/-3 (no encontrado/parcial/peque?o) est? dentro de FUN_0048bc80 / FUN_0048b870 y sus subrutinas (FUN_0048d800, FUN_0048dfb0, ...); Ghidra lo descompil? pero el resultado exacto de -2/-3 se ve en el uso del llamador (ver ?2.4). La llamada devuelve <0 para rechazo y >=0 para objeto v?lido.

### 2.4 Uso en el bucle principal (ensamblador reconstruido)

Ventana 0x477de1..0x477fa6 (core, funci?n grande):
`sm
; si object-detect habilitado (f94e) y NO (otro modo activo que ya posicion?)
CALL FUN_0048eb30(enable_flag)          ; 0x477cf9
; ... (camino alterno cuando f980 activo: set_threshold + detect con modo distinto)
CMP  EAX, -1
JNZ  check_-2
INC  [ebp-0x2060]                        ; contador: no planet detected
; (si save_rejected f94c) guarda frame como "no_object_<n>"
JMP  skip_frame

check_-2:
CMP  EAX, -2
JNZ  check_-3
INC  [ebp-0x2058]                        ; contador: partial planet detected
; (si save_rejected) guarda "partial_object_<n>"
JMP  skip_frame

check_-3:
CMP  EAX, -3
JNZ  check_ok
INC  [ebp-0x205c]                        ; contador: diameter below minimum
; (si save_rejected) guarda "too_small_<n>"
JMP  skip_frame

check_ok:
TEST EAX, EAX
JNS  object_ok  -> contin?a a c?lculo de centro @XPOS/@YPOS
; else skip
`

### 2.5 "Reject frames..." (lo que quer?as evitar)

Comportamiento observado:
- **No hay modo "no rechazar pero s? centrar" independiente en este flujo**: cuando la detecci?n falla (-1/-2/-3) el c?digo incrementa el contador y salta a skip_frame (no emite el frame como procesado en ese camino). Eso es un descarte duro del frame.
- Save Rejected Frames (SAVE_REJECTED, -saverejected, GUI: "Save Rejected Frames") controla si adem?s se guarda una copia en 
ejected/ con prefijo 
o_object_ / partial_object_ / 	oo_small_. No evita el descarte; solo lo conserva en disco.
- Reject Frames Without Anchor Feature / Reject Frames Without Complete Area Of Interest son rechazos **separados** (AFB/AOI, ver ?4).
- Otros descartes duros (tambi?n "reject"): overexposed (overexposed_), no AFB (
o_afb_), no AOI (
o_aoi_), por calidad (discarded by quality), por output-frame-drop.

**Implicaci?n para AstroTracker:** en nuestro proyecto la regla es "nunca descartar frames aunque el tracking se pierda" (y lo cumplimos con TrackStatus LOST/UNCERTAIN + fallback). PIPP hace lo contrario: descarta. Para replicar PIPP-like detection pero sin descarte, hay que separar "detecci?n fallida" de "drop frame": si falla, marcar LOST y mantener el ?ltimo offset/ROI conocido (o pasar sin recentrar), pero **seguir emitiendo el frame**.

## 3. Centrado del objeto ("Center the object in each frame")

Cuando el objeto es v?lido (>=0), PIPP calcula el centro desde el bounding box del objeto guardado en el objeto imagen (	his+0xd10..0xd1c = left, top, right, bottom):

`sm
; 0x477fbc..0x478024
MOV ECX, [EBX+0xd10]   ; left
MOV EAX, [EBX+0xd18]   ; right
SUB EAX, ECX
CDQ; SUB EAX,EDX; SAR EAX,1; ADD EAX,ECX   ; centerX = left + (right-left)/2
PUSH EAX; PUSH "@XPOS=%0d\n"
...
MOV ECX, [EBX+0xd14]   ; top
MOV EAX, [EBX+0xd1c]   ; bottom
; centerY = top + (bottom-top)/2
PUSH EAX; PUSH "@YPOS=%0d\n"
`

Tambi?n emite @FNUM y @FCNT. El recorte/centrado real se aplica luego (la funci?n grande contin?a con crop/offset usando estos valores y las opciones de crop/AOI). La opci?n GUI es CENTRE_PLANET / "Center the object in each frame to make... stabilisation".

## 4. AFB / AOI (Anchor Feature Box / Area Of Interest) ? "surface feature"

### 4.1 Opciones GUI

- AOI: Enable (AOI_ENABLE), AOI_X/Y/WIDTH/HEIGHT, AOI_REJECT ("Reject Frames Without Complete Area Of Interest"), AOI_CROP (-aoi_crop), Show AFB/AOI.
- AFB: AFB_X/Y/WIDTH/HEIGHT, AFB_REJECT ("Reject Frames Without Anchor Feature"), "Anchor Feature Box (AFB)", "Specify the width/height of the Anchor Feature Box".
- Surface: Enable Surface Feature Tracking (SURFACE_FEATURE_TRACKING_EN, -en_surface_feature_tracking), Enable Surface Stabilisation, modo STABILISE_SURFACE_MODE.

### 4.2 Setup AFB (descompilado)

`c
// 0x498220 (simplificado por Ghidra)
undefined4 FUN_00498220(void *this, u32 img, int w, int h, char param_4, ..., 
    int afb_x, int afb_y, int afb_w, int afb_h, int aoi_x, int aoi_y, int aoi_w, int aoi_h, u8 param_15) {
  // guarda AFB (x,y,w,h) en this+0x18..0x24, imagen en this+0..+8
  // clamp AFB dentro de imagen
  if (aoi_x < 0) { /* desactiva AOI: this+0x15c..0x17c = -1 */ }
  else { /* calcula rect?ngulo AOI permitido relativo a AFB */ }
  // divide AFB en bloques de 16 px: iVar2 = (afb_w/16), iVar1 = (afb_h/16)
  // rasteriza frame a buffer y construye plantilla/referencia:
  FUN_0049a4b0(this, this+0x18, this+0x1c, buffer);  // referencia pos AFB
  FUN_0049a330(this, this+0x18, this+0x1c, buffer);
  return 0;
}
`

### 4.3 B?squeda AFB por frame (descompilado)

`c
// 0x499c10
int FUN_00499c10(void *this, int frameBuf, int *out_dx, int *out_dy,
                 int *p4,int *p5,int *p6,int *p7) {
  if (this+0x40 == 0 || this+0x28 == 0) return -5; // AFB no inicializado
  // 1) rasteriza frame actual a buffer
  FUN_00497870(this, buffer);
  // 2) b?squeda gruesa por bloques (paso 16 px) alrededor de posici?n esperada
  rc = FUN_00499600(this, buffer, this+0x40, afb_w>>4, afb_h>>4, &x, &y);
  // 3) refinamiento fino si gruesa OK
  if (rc == 0)
    rc = FUN_004988e0(this, buffer, this+0x28, x,y, afb_w,afb_h, &x,&y, p4,p5,p6,p7);
  // 4) actualiza referencia si tracking OK y flag this+0x180
  if (rc == 0 && this+0x180) { actualiza plantilla en (x,y); }
  *out_dx = x - ref_x;  *out_dy = y - ref_y;  // desplazamiento
  return rc; // 0 = encontrado, <0 = no encontrado
}
`

En el bucle principal (0x47804a..0x4781cd): si AFB/AOI activo, para primer frame configura (FUN_0048eeb0 setup) y para siguientes busca (FUN_0048f1e0 -> FUN_00499c10). Si devuelve -2 y oi_reject activo => incrementa contador "no AOI found" y guarda 
o_aoi_ (skip). Si devuelve -1 y fb_reject activo => "no AFB found" / 
o_afb_ (skip). Si OK, usa el desplazamiento devuelto para alinear.

## 5. Calidad (quality estimation / weighting / reorder)

Strings: Quality Algorithm: PIPP Default / Old (As taken from Ninox) / Histogram. GUI: Enable Quality Estimation, Enable Quality Weighting, Only Keep The Best Quality Frames, Reorder Frames In Quality Order, Quality Limit %/count, -n buffers (Using %d RAM buffers for quality selection).

### 5.1 C?lculo de calidad (descompilado, n?cleo)

FUN_004a1470 (0x4a1470) ? calcula m?trica de calidad por frame. Puntos clave:
- si mode == 2: usa FUN_004a2140 (histograma) normalizado por ?rea ROI -> calidad tipo histograma.
- si mode == 3: usa FUN_004a1d90 (suma de luminancia sobre p?xeles > umbral) ? parecido a "brightness sum / Ninox viejo".
- si mode == 0/1 (default): submuestrea ROI en bloques (FUN_004a1970 suma luminancia por bloque), construye una grilla downsampled, normaliza por los 3 mejores valores (local_24[3..5] promedio), aplica un blur 3x3 (FUN_004a1c70) y mide contraste/detalle (FUN_004a1130). Repite a varias escalas (local_80 step por 	his+0x34) y acumula. Devuelve sqrt(...) para modos 0/1.

FUN_004a1970 (0x4a1970) ? submuestreo: suma luminancia por bloque; soporta 8-bit mono/RGB, 16-bit, y modos con LUT gamma (case 3) y RGB->luma 299/587/114 (case 6/default). Devuelve promedio por bloque.
FUN_004a2140 (0x4a2140) ? histograma de luminancia (256 bins) y devuelve posici?n del percentil alto (cuenta desde 255 hacia abajo hasta acumular ~50) ? m?trica de "brillo/contraste" tipo histograma.
FUN_004a1d90 (0x4a1d90) ? suma (64-bit) de luminancia de p?xeles por encima de 	his+4 (umbral), para 8/16-bit y modos luma/RGB.

### 5.2 Reordenado / descarte por calidad

En el flujo (0x47b400+): inicializa lista de calidad FUN_004a2450/2630/2490; si quality enabled, itera frames seleccionados, calcula % progreso (@QSORT), opcionalmente "Include Quality Value In Filename" y "Reorder Frames In Quality Order" (qualitysortingCB / QUALITY_REORDER), y decide mantener/descartar seg?n l?mite ("Only Keep The Best Quality Frames", qualityframelimitCB). El descarte por calidad incrementa contador dfe0 -> "Frames discarded by quality".
Tambi?n existe "quality weighting" (duplicate images for quality weighting): duplica frames seg?n calidad (crea copias) en vez de solo reordenar.

## 6. Sobreexposici?n y otros rechazos

- overexposed (0x477bd6): si contador sobreexpuestos > l?mite, marca y salta (overexposed_ guardado si save_rejected). El conteo lo hace FUN_0048e440 (0x48e440): cuenta p?xeles con valor saturado (8-bit == 255, 16-bit == 0xffff, por componente RGB) hasta param_1 (l?mite); devuelve -1 si supera.
- Frames discarded by output frame drop option (contador separado).

## 7. Mapa r?pido (funciones descompiladas ?tiles)

| Direcci?n | Nombre Ghidra | Rol |
|---:|---|---|
| 0x4764be | Catch_All@004764be | Contenedor gigante (main loop fusionado por Ghidra; decompilaci?n ?til no disponible) |
| 0x48eb30 | FUN_0048eb30 | dispatch detecci?n objeto (8/16-bit) |
| 0x48b870 | FUN_0048b870 | detecci?n objeto 8-bit (downsample 3x3 + umbral por fondo) |
| 0x48bc80 | FUN_0048bc80 | detecci?n objeto (camino alterno) ? llamado por dispatch |
| 0x48ec10 | FUN_0048ec10 | dispatch c?lculo umbral (8/16-bit) |
| 0x48c440 | FUN_0048c440 | umbral/fondo 8-bit (media de columnas muestreadas) |
| 0x48c700 | FUN_0048c700 | umbral/fondo 16-bit |
| 0x48e440 | FUN_0048e440 | conteo de p?xeles sobreexpuestos (saturados) |
| 0x48ed00 | FUN_0048ed00 | lectura de max pixel (promedio top-25) para @MAX_PIXEL |
| 0x48e590 | FUN_0048e590 | conversi?n a luma/escala de canales (modos 3..6 y default) |
| 0x48eeb0 | FUN_0048eeb0 | setup AFB/AOI (asigna estructura, llama FUN_00498220) |
| 0x48f1e0 | FUN_0048f1e0 | buscar AFB/AOI en frame -> devuelve dx/dy y bbox |
| 0x498220 | FUN_00498220 | inicializa AFB/AOI (clamp, bloques 16px, plantilla) |
| 0x499c10 | FUN_00499c10 | matching AFB: coarse (FUN_00499600) + fine (FUN_004988e0) |
| 0x4a1470 | FUN_004a1470 | calidad (dispatcher por algoritmo/modo) |
| 0x4a1970 | FUN_004a1970 | calidad: suma luminancia por bloque (submuestreo) |
| 0x4a1c70 | FUN_004a1c70 | calidad: blur 3x3 sobre grilla downsampled |
| 0x4a2140 | FUN_004a2140 | calidad: histograma -> percentil alto |
| 0x4a1d90 | FUN_004a1d90 | calidad: suma luminancia sobre umbral (Ninox-like) |

## 8. Qu? llevar a AstroTracker (recomendaci?n pr?ctica)

1. **Separar detectar / centrar / rechazar** (PIPP los acopla). En AstroTracker: detectar -> si falla, TrackStatus::LOST y mantener ?ltimo offset (NO descartar frame) -> seguir emitiendo.
2. **Modos equivalentes**: nuestro Object/Centroid y Surface/Template ya existen; PIPP confirma el modelo de dos v?as (objeto completo vs feature de superficie/anchor box).
3. **Umbral auto por fondo** (media de columnas muestreadas) es barato y ?til como fallback; nuestro pipeline ya usa Otsu/threshold ? se puede ofrecer como modo "auto simple".
4. **AFB = template anchor con caja fija** (coarse-to-fine 16px -> refinado). Muy parecido a nuestro TemplateTracker + ROI; la idea de "anchor feature box" y "AOI crop" es buena para UI.
5. **Calidad**: PIPP calcula calidad para reordenar/ponderar/descartar; en AstroTracker la calidad puede usarse para ponderar el suavizado/confianza, nunca para descartar frames.
6. **Nunca** copiar c?digo descompilado a src/; reimplementar limpio (GPLv3, C++17, OpenCV).

## 9. Evidencia (referencias de xref/strings)

- "Frames discarded with no/partial planet..." @ 0x510ed0/0x510f08/0x510f40/0x510f6c/0x510f98/0x510fd4/0x511004/0x511028 (refs 0x47e11c..0x47e1d3)
- Detecci?n/pos: @XPOS/@YPOS/@FNUM/@FCNT @ 0x477fd2..0x478019; @DETECT_THRESHOLD @ 0x477dd4
- AFB/AOI: "no_aoi_" 0x4780e6, "no_afb_" 0x47816a; setup 0x48eeb0, find 0x48f1e0
- Calidad: "Quality Algorithm..." 0x47e25c..0x47e271; "Using %d RAM buffers..." 0x47829a; "duplicate images..." 0x47de58
- CLI flags (core): -centre/-center/-en_surface_feature_tracking/-aoi_*/-afb_*/-freject/-saverejected/-test_run

*Fin del informe (evidencia: Ghidra 12.2 sobre pipp_core.exe 5b36abe5..., PIPP.exe 811fb3b3...).*

## 10. Funciones nativas adicionales descompiladas (AFB matching / detección 16-bit)

### 10.1 Detección objeto 16-bit (camino alterno) — FUN_0048bc80 (0x48bc80)
Igual estructura que 8-bit pero sobre 16-bit: downsample 3x3, convierte RGB16 a luma con pesos R*0.072 + G*0.587 + B*0.299 (/1000), calcula perfil de máximos por fila (ventana 5), fondo = media de 5, cuenta brillantes (> fondo) y devuelve métrica (meanBright - fondo) empaquetada (con desplazamiento >>8 por 16-bit). Esto confirma que la detección es por luminancia umbralizada respecto a fondo estimado (no por borde/contorno).

### 10.2 Rasterización a buffer 8-bit para AFB — FUN_00497870 (0x497870)
Convierte frame fuente (8/16-bit, mono/RGB) a buffer 8-bit de luminancia. Soporta 8-bit mono/RGB directo, o RGB->luma 0.299*R + 0.587*G + 0.114*B (coeficientes enteros 299/587/72 /1000). 16-bit: toma byte alto (>>8) o luma 16-bit luego >>8. Profundidades intermedias: shift (bits-8).

### 10.3 Plantilla AFB (referencia) — FUN_0049a4b0 (0x49a4b0) / FUN_0049a330 (0x49a330)
Construyen la referencia de la Anchor Feature Box: extraen subimagen AFB, calculan min/max/suma, construyen LUT de normalización (FUN_00497b90) y remapean píxeles.
- 0x49a4b0 construye referencia en resolución de bloques (this+0x38/0x3c) y guarda suma (this+0x54).
- 0x49a330 construye referencia a resolución completa (this+0x20/0x24), calcula suma y además varianza/energía (this+0x188/0x18c, luego >>1) usada como criterio de calidad/confianza del match.

### 10.4 Matching AFB coarse-to-fine — FUN_00499600 (0x499600) + FUN_004988e0 (0x4988e0)

Coarse (0x499600, paso en grilla de bloques): downsamplea frame y plantilla (FUN_00499dd0). Para cada posición candidata (barrido con margen 1 bloque) calcula histograma 256 bins y suma; deriva estadísticas (5-bin low/high, brillo medio). Rechaza candidatos por gates: rango de brillo/contraste, ratio de brillo 0.5..1.5, diferencia de contraste mínima (>0x18). Para candidatos que pasan el gate construye LUT de normalización por candidato y calcula SSE/SAD (suma de diferencias al cuadrado) entre bloque candidato normalizado y plantilla; conserva el mínimo. Salida: posición coarse *param_5 = x*blockW, *param_6 = y*blockH.

Fine (0x4988e0, refinamiento píxel): trabaja en ventana +/- (afb_w/16, afb_h/16) alrededor de la posición coarse. Construye buffer local (box-filter 5x5, 17 muestras) para suavizado. Para cada desplazamiento fino estima brillo/ganancia (muestreo paso 2), construye LUT, luego calcula error (SSE/SAD) a resolución submuestreada (paso 4x2) contra la plantilla; poda si el error parcial supera local_8c>>2. Selecciona el mínimo error; aplica restricción AOI si está activa (this+0x15c.. límites, this+0xc flag). Si el mejor error no mejora la varianza de referencia (this+0x188), devuelve -1. Salida: *param_7/8 posición refinada (x,y) y opcionalmente bbox AOI (*param_9..12).

Resumen: el surface feature tracking de PIPP es template matching por bloque (anchor box) con normalización de brillo/contraste por LUT, gate por histograma/contraste y métrica de error tipo SSD/SAD, coarse-to-fine (16 px -> refinado). No es optical flow ni correlación de fase; es búsqueda por correspondencia de parche.

## 11. Nota sobre la GUI (.NET)

PIPP.exe es C# WinForms (.NET Framework 4.0 Client Profile, x86). Se puede descompilar a C# casi 1:1 con ILSpy (ya instalado en C:\Users\dislexions\AppData\Local\Programs\ILSpy\ILSpy.exe) abriendo third_party/PIPP/PIPP.exe. El intento de instalar ilspycmd via dotnet tool install fallo por incompatibilidad de SDK/config NuGet en este equipo; usar la GUI de ILSpy.

## 12. GUI (Form1.cs, C# decompilado con ILSpy) — mapeo real de opciones

Form1.cs es solo la GUI WinForms: **no contiene matemáticas de detección/centrado/estabilización**. Construye argumentos CLI y lanza pipp_core.exe (stdin/stdout). La lógica real está en pipp_core.exe (nativo), documentada arriba.

Puntos clave confirmados en Form1.cs:

- **Ejecución**: pipp_core.exe en el mismo directorio; args por stdin (-gui, y -test_run / -sdp en modo test). "Test Options" / "Test Detect Threshold" = do_test_run() -> -test_run (+ -sdp si "show detected pixels").
- **Object/Planetary (stabilise_objectRB + checkplanetCB)**: añade -chk, -ms=<minsizeNUD> (tamaño mínimo), -mp=<thresholdNUD> solo si umbral manual (auto-threshold desmarca el manual). Centrado: -ctr si centreplanetCB. Sombra lunar: -shdw=<index>.
- **Surface/AFB (stabilise_surfaceRB + enableSurfaceTrackingCB)**: -en_surface_feature_tracking; opcional -en_ss; -afb_x/y/width/height; -freject si "Reject Frames Without Anchor Feature"; AOI: -aoi -aoi_x/y/width/height y -aoi_reject / -aoi_crop según opciones.
- **Rechazo/guardado**: menú SAVE_REJECTED -> -sr (solo guarda rechazados; no desactiva el rechazo). **No existe en GUI ningún flag para "no rechazar" fallos de detección de objeto** (no-object/partial/too-small/overexposed); esos descartes los decide el core (ver §2.4/2.5).
- **Calidad**: -q / -q=<n> / -qpcnt=<n> (limitar), -nr (no reordenar), -qold (Ninox), -qhisto, -qtotal, -qmin/-qmax/-qinc, -qw (weighting).
- **Otros**: -oe=<%> overexposed, -hs/-hs_bp/-hsrgb, -convmono=..., -flip_x/y, -rotate90/180/270, crop -cx/-cy, offset -ox/-oy.

Conclusión para AstroTracker: el comportamiento "rechazar frame cuando falla la detección" es del core (no configurable a "no rechazar" en PIPP). Nuestra implementación debe mantener la detección/centrado pero nunca dropear frames (marcar LOST y conservar frame).
