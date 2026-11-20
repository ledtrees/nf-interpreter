---
name: project-release-branch
description: "Ветку release двигает только release-native.ps1 из ledtrees-esp32, вручную не трогать"
metadata:
  node_type: memory
  type: project
---

Ветка `release` в nf-interpreter двигается только скриптом `ledtrees-esp32/scripts/release-native.ps1`: он делает `merge --ff-only dev` в `release` здесь и в `main` ledtrees-idf-components, ставит в оба репозитория один тег версии натива и пушит `dev`, релизную ветку и тег. Пайплайн ledtrees-esp32 читает вершины релизных веток натива.

Цепочка синхронизации с upstream: `upstream/main` → merge в `main` → `Merge branch 'main' into dev` → (после прогона на железе) скрипт релиза. `main` скрипт не пушит — его пушить отдельно.

**Why:** 20 ноября 2026 агент после слияния upstream вручную передвинул `release` на `dev`; владелец остановил: «релиз пока не выпускай, это делает скрипт, сделаем как прогоним».

**How to apply:** после слияний оставлять `release` на `origin/release`; не делать `git fetch . dev:release` и не пушить `release`. Релиз — только запуском скрипта по поручению, после проверки на плате. Общий цикл проверки — [[project-ledtrees-workflow]].
