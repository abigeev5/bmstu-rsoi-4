# Деплой в Kubernetes

Как это работает:

1. На push в `master` (и на PR в `master`) CI собирает сервисы, прогоняет unit-тесты.
2. Образы публикуются в Docker Hub: `docker.io/<DOCKERHUB_USERNAME>/<service>:<commit SHA>`.
3. CI ставит в namespace `test` Postgres ([k8s/postgres](../k8s/postgres)), затем каждый сервис одним и тем же
   чартом [k8s/service](../k8s/service) со своим файлом параметров из [k8s/values](../k8s/values).
4. Наружу публикуется только Gateway, через Ingress. Тесты ([scripts/test-script.sh](../scripts/test-script.sh))
   ходят на Gateway и выключают/включают deployment `loyalty`.

| Release | Чарт | Порт | Параметры |
|---|---|---|---|
| `postgres` | `k8s/postgres` | 5432 | один экземпляр, базы `reservations`, `payments`, `loyalties`, пользователь `program` |
| `reservation` | `k8s/service` | 8070 | [values/reservation.yaml](../k8s/values/reservation.yaml) |
| `payment` | `k8s/service` | 8060 | [values/payment.yaml](../k8s/values/payment.yaml) |
| `loyalty` | `k8s/service` | 8050 | [values/loyalty.yaml](../k8s/values/loyalty.yaml) |
| `gateway` | `k8s/service` | 8080 | [values/gateway.yaml](../k8s/values/gateway.yaml), Ingress |

У каждого сервиса liveness и readiness probe на `GET /manage/health`.
Таблицы и тестовые данные сервисы создают сами при старте.

## Один раз настроить

Нужны `kubectl` и `helm` на своей машине.

### 1. Кластер

Пошагово для Yandex Cloud: [yandex-cloud.md](yandex-cloud.md). В другом облаке: Managed Kubernetes,
2–3 worker-ноды, публичный адрес у API, ноды с выходом в интернет (образы тянутся из Docker Hub). Проверить:

```bash
kubectl get nodes
```

Должен быть StorageClass по умолчанию (для диска Postgres), у managed-кластеров он есть: `kubectl get storageclass`.

### 2. Ingress Controller

Traefik (этот же контроллер использовался при проверке в k3s); чарт сервисов по умолчанию ставит
`ingressClassName: traefik`:

```bash
helm upgrade --install traefik traefik --repo https://traefik.github.io/charts   --namespace traefik --create-namespace
kubectl get service -n traefik traefik   # ждать EXTERNAL-IP
```

Сервис Traefik имеет тип LoadBalancer, облако создаёт для него балансировщик с публичным IP.
Другой контроллер тоже подойдёт, тогда при деплое Gateway нужно передать его класс:
`--set ingress.className=<класс>` (список: `kubectl get ingressclass`).

### 3. Namespace и доступ для CI

kubeconfig от провайдера обычно получает токен через его CLI (`yc`, `gcloud`, ...), которого нет в CI.
Поэтому CI ходит в кластер от ServiceAccount с правами только на namespace `test`:

```bash
kubectl create namespace test
kubectl create serviceaccount ci -n test
kubectl create rolebinding ci-admin -n test --clusterrole=admin --serviceaccount=test:ci
kubectl apply -f - <<EOF
apiVersion: v1
kind: Secret
metadata:
  name: ci-token
  namespace: test
  annotations:
    kubernetes.io/service-account.name: ci
type: kubernetes.io/service-account-token
EOF

SERVER=$(kubectl config view --minify -o jsonpath='{.clusters[0].cluster.server}')
CA=$(kubectl get secret ci-token -n test -o jsonpath='{.data.ca\.crt}')
TOKEN=$(kubectl get secret ci-token -n test -o jsonpath='{.data.token}' | base64 -d)
cat > ci-kubeconfig <<EOF
apiVersion: v1
kind: Config
clusters:
  - name: cluster
    cluster:
      server: $SERVER
      certificate-authority-data: $CA
users:
  - name: ci
    user:
      token: $TOKEN
contexts:
  - name: ci
    context:
      cluster: cluster
      user: ci
      namespace: test
current-context: ci
EOF
KUBECONFIG=ci-kubeconfig kubectl get pods   # проверка: No resources found
base64 -w0 ci-kubeconfig                     # это значение секрета KUBE_CONFIG
```

Файл `ci-kubeconfig` после этого удалить, в репозиторий его не класть.

### 4. Docker Hub

В Docker Hub: *Account settings → Personal access tokens → Generate*, права Read & Write.
Репозитории создаются при первом push. Они должны быть публичными (по умолчанию так), иначе кластеру
нужен imagePullSecret.

### 5. Секреты и переменные GitHub

*Settings → Secrets and variables → Actions*:

| Тип | Имя | Значение |
|---|---|---|
| Secret | `DOCKERHUB_USERNAME` | логин Docker Hub |
| Secret | `DOCKERHUB_TOKEN` | токен из шага 4 |
| Secret | `KUBE_CONFIG` | base64 kubeconfig из шага 3 |
| Variable (необязательно) | `GATEWAY_URL` | `http://<EXTERNAL-IP Ingress Controller>` из шага 2, без `/` в конце |

CI подставляет `GATEWAY_URL` в `baseUrl` файла [v2/postman/environment.json](../v2/postman/environment.json)
перед тестами; в репозитории там остаётся `http://localhost:8080` для локального запуска. Без переменной
CI берёт адрес из статуса Ingress `gateway` (его заполняет Ingress Controller, Traefik делает это сам).

После этого каждый push в `master` собирает, деплоит и тестирует свой коммит.

## Деплой руками

```bash
REGISTRY=docker.io/<DOCKERHUB_USERNAME>
TAG=<commit SHA или latest>
helm upgrade --install postgres k8s/postgres -n test --wait
for service in reservation payment loyalty gateway; do
  helm upgrade --install "$service" k8s/service -n test -f "k8s/values/$service.yaml" \
    --set image.registry="$REGISTRY" --set image.tag="$TAG" --wait
done
curl "http://<EXTERNAL-IP>/api/v1/hotels?page=1&size=10"
```

Образы с тегом `latest` собираются так:

```bash
cmake --preset release && cmake --build --preset release
DOCKER_REGISTRY=docker.io/<DOCKERHUB_USERNAME> docker compose build --push
```

## Тесты

Из корня репозитория, нужны `kubectl` (смотрит в кластер) и `newman`:

```bash
# baseUrl в v2/postman/environment.json -> http://<EXTERNAL-IP>
./scripts/test-script.sh v2 loyalty test
```

## Локально

`docker compose up` по-прежнему поднимает всё локально (Postgres и сервисы на портах 8050–8080).
