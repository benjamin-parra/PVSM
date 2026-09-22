## AWS: reglas obligatorias

Cargar la skill `pvsm-aws` (`~/.claude/skills/pvsm-aws/SKILL.md`) antes de proponer, preparar o lanzar cualquier cosa en AWS: trae la lista de verificación previa, la operación, el cierre y el catálogo de errores que ya costaron dinero.

Leer `/home/sera/Proyectos/pvsm-bench/cloud/AWS-REGLAS.md` antes de proponer o lanzar cualquier cosa en AWS. Resumen:

- **NUNCA se depura con AWS** (levantar y cerrar una instancia ya cuesta ~0.4–0.8 USD): ni para ver qué pasa ni para buscar la causa de un fallo; eso es local, Logen, Patagón o simulaciones.
- El gasto es de la autora. Nunca lanzar sin un "sí, lanza" explícito tras mostrar: la pregunta, la matriz exacta mínima, costo esperado y tope (por defecto ≤ 1.5 USD). Un sí vale para una corrida.
- Primero lo gratis: resultados existentes, Logen, Patagón, local. Se compila en local, nunca en la instancia. No se prueba en una instancia chica: `cloud/preflight.sh`.
- `cloud/orchestrate.sh` exige `pkg/.preflight/<huella>.ok` y un costo máximo ≤ `AWS_MAX_USD`; no saltarse las puertas.
- Al terminar: 17 regiones en cero, guardias detenidas, `cloud/ledger.txt` al día, costo real informado.
