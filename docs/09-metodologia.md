# Metodología: qué medimos y qué llamamos competitivo

Este documento fija el alcance de las afirmaciones empíricas. No describe código;
describe qué entradas aceptamos, qué cronometramos y bajo qué condiciones
consideramos que una comparación es válida. Todo lo de aquí sale de problemas
concretos que aparecieron midiendo, no de principios abstractos.

## 1. Qué es una entrada válida

### 1.1 Tipo de clave

Aceptamos claves **escalares, de ancho fijo, trivialmente copiables y totalmente
ordenadas** por el operador `<` natural del tipo: `u8`/`i8` … `u64`/`i64`,
`f32`/`f64`.

Quedan **fuera del alcance**, y hay que decirlo en vez de dejarlo implícito:

- pares clave-valor y registros con carga útil,
- cadenas y claves de longitud variable,
- tipos con comparador definido por el usuario que no sea el orden natural,
- `NaN` en los tipos de coma flotante (no hay orden total).

Esta frontera no es cosmética. Es la que justifica excluir `KEY_TYPE=2`
(`KeyValue<i64,i64>`) de Origami de la comparación: no es que sea inconveniente,
es que está fuera de lo que afirmamos.

### 1.2 El orden es parte del contrato

Una implementación tiene que ordenar según el orden natural **del tipo con
signo que dice soportar**. No basta con que la salida esté ordenada bajo *algún*
orden.

Esto salió de un caso real: la configuración `KEY_TYPE=1` de Origami ordena
claves de 64 bits como si fueran sin signo. Con claves negativas su salida está
perfectamente ordenada… en orden sin signo, y por tanto mal ordenada como `i64`.
Cuando esto ocurre hay dos salidas honestas, y elegir una es una decisión de
diseño experimental que hay que declarar:

1. reportar la celda como incorrecta, o
2. restringir el dominio de entrada a donde ambas implementaciones coinciden
   (claves no negativas) y **decir que se restringió y por qué**.

Nosotros hacemos (2) para las claves de 64 bits, y (1) en todo lo demás.

### 1.3 Distribuciones

Se generan con los **generadores de PBBS**
(`testData/sequenceData/sequenceData.h`), no con un PRNG propio. La razón es de
credibilidad, no de calidad: un generador de terceros no puede haberse elegido
para favorecernos.

| distribución | generador PBBS | qué tensiona |
|---|---|---|
| uniforme, rango completo del tipo | `randIntRange` sin reducir | caso base; máxima entropía de clave |
| uniforme, rango `[0,n)` | `randIntRange` (convención `-r n` de PBBS) | claves de pocos bits; favorece a los ordenadores por dígitos |
| exponencial | `expDist` | sesgo fuerte; desequilibra el particionado por muestreo |
| casi ordenada | `almostSorted` | entrada adversaria para quien asume pivotes aleatorios |

Cada blob lleva un `.json` al lado con generador, semilla, rango y `n`. La
procedencia se cita; "uniforme aleatorio" no es una descripción reproducible.

### 1.4 Tamaños

`n` debe cubrir al menos de **residente en caché** a **claramente fuera de L3**,
porque el régimen limitado por cómputo y el limitado por memoria ordenan a los
algoritmos de forma distinta y quedarse en uno solo es engañoso. Un barrido que
solo mira `n` grande esconde las ventajas de cómputo; uno que solo mira `n`
pequeño esconde el techo de ancho de banda.

Si el rango de `n` se recorta por una limitación **de un competidor** (a Origami
le hace falta `n ≥ 2^26` para no corromper la salida), se declara como
limitación suya y no como elección nuestra.

## 2. Qué se mide

- **Solo la llamada a ordenar.** Carga de datos, generación y verificación van
  fuera del cronómetro.
- **Los datos se restauran desde una copia maestra antes de cada repetición**,
  fuera del cronómetro. Ordenar sobre datos ya ordenados mide otra cosa.
- **Una pasada de calentamiento sin cronometrar**, para no cobrar a nadie el
  primer toque de páginas ni la creación del equipo de hilos.
- **R repeticiones**, y se reporta la **mediana**. Se conserva el tiempo de cada
  repetición en el CSV crudo para que el análisis pueda elegir otro estimador.
- **Cada implementación en su mejor ajuste**, barrido explícitamente (`min_k` en
  Origami, `B` en PVSM, afinidad en ambos). Comparar contra una configuración
  por defecto de otro es una victoria vacía.

### 2.1 Asimetrías que hay que declarar, no esconder

Ninguna comparación entre implementaciones distintas es perfectamente simétrica.
La regla es: **cuantificarlas y publicar la corrección**, no fingir que no
existen ni "arreglarlas" tocando el código ajeno.

- **Memoria auxiliar.** Quien ordena fuera de sitio paga su reserva; quien ordena
  en sitio paga su scratch. Se declara quién reserva qué y si la reserva está
  dentro o fuera de la región cronometrada.
- **Arranque de hilos.** Si una implementación crea hilos dentro de la llamada
  (Origami lo hace, en cada repetición) y otra reutiliza un pool creado en el
  calentamiento (PVSM con OpenMP), se mide el coste por separado y se da una
  columna corregida. Medido aquí: 0.3%–4% según `n` y número de hilos.
- **Runtime de C.** Enlazar el CRT estático o dinámico no afecta igual a las dos:
  la que usa el heap del CRT gana ~3-5%, la que reserva con `VirtualAlloc` propio
  no se mueve. Se usa el mismo CRT para ambas y se declara qué configuración se
  eligió **y por qué motivo**; si el motivo no es el rendimiento, decirlo.
- **Afinidad de hilos.** Distinta política cambia los resultados más que muchas
  diferencias algorítmicas (aquí: `spread` > sin anclar > `close`, hasta 13%).
  Se reporta la política y se justifica.

### 2.2 Condiciones del entorno

Si la máquina está **compartida** con otras cargas, las razones solo son válidas
**entre mediciones de la misma corrida**. Comparar una implementación medida hoy
contra otra medida ayer no vale: el techo de ancho de banda se mueve. Cualquier
comparación A/B se ejecuta en el mismo trabajo.

## 3. Cuándo una implementación cuenta como punto de comparación

**La corrección es una condición de entrada, no una métrica.** Una celda
`(implementación, tipo, n, hilos, parámetro)` solo entra en el análisis de
tiempos si la salida es una permutación correctamente ordenada de la entrada en
**todas** sus repeticiones.

Las celdas que fallan **se reportan como fallos; nunca se omiten en silencio**.
Omitirlas convierte un competidor frágil en uno rápido. Cuando un competidor
tiene un parámetro de ajuste, se informa de cuántos de sus ajustes producen
salida correcta (`3/3`, `2/3`, `0/3`): es información sobre robustez que una
marca binaria "correcto sí/no" destruiría.

Una implementación que no puede resolver una celda no "pierde" esa celda: queda
**fuera de alcance** en ella, y eso se dice explícitamente.

## 4. Qué llamamos competitivo

Sea `t_A(c)` la mediana de la implementación `A` en la celda `c`, cada una en su
mejor ajuste, con las correcciones de §2.1 aplicadas.

- **`A` es más rápida que `B` en `c`** si `t_B(c)/t_A(c) > 1 + δ`, con `δ` el
  margen de ruido de la plataforma, estimado de la dispersión entre repeticiones
  y entre corridas repetidas. En el nodo compartido usado aquí, `δ ≈ 5%`.
  Diferencias por debajo de `δ` se reportan como **empate**, no como victoria.
- **`A` es competitiva con `B`** si no es más lenta que `B` por encima de `δ` en
  ninguna celda dentro del alcance de §1, y es más rápida en al menos una región
  identificable del espacio `(tipo, n, hilos)`.
- **`A` domina a `B`** si es más rápida por encima de `δ` en **todas** las celdas
  del alcance.

Tres exigencias que van con esto:

1. **Una razón sin su celda no significa nada.** "2.1x más rápido" es una
   afirmación incompleta; el número se acompaña siempre de `(tipo, n, hilos)`.
   Si la ventaja varía con los hilos —y aquí varía mucho— se reporta el rango
   completo y la tendencia, no el extremo favorable.
2. **La robustez se reporta junto a la velocidad.** Un competidor que corrompe la
   salida en parte de la rejilla no es simplemente "más lento"; es una propiedad
   distinta y se informa aparte.
3. **Escalar peor es un resultado, no un defecto del montaje.** Si nuestra ventaja
   se estrecha al subir hilos, se dice. Antes de atribuirlo al entorno hay que
   descartar el entorno con un control explícito.
