# Кластер в Yandex Cloud

Создание Managed Kubernetes в Yandex Cloud под этот проект. После этого — шаги 2–5 из [deploy.md](deploy.md)
(Traefik, доступ для CI, Docker Hub, секреты GitHub).

Итог: зональный кластер с публичным API, 2 ноды с публичными IP (тянут образы из Docker Hub),
Traefik за Network Load Balancer с публичным IP, на который смотрят тесты.

Команды — bash (удобно в WSL Ubuntu). Флаги `yc` иногда меняются: если команда ругается, смотреть
`yc <команда> --help`. Всё то же самое можно сделать в консоли (console.yandex.cloud) с теми же параметрами.

## 0. Аккаунт и деньги

- Зарегистрироваться, создать платёжный аккаунт с привязанной картой. Новым физлицам в РФ даётся
  стартовый грант (не меньше 4 000 ₽, действует 60 дней); на Kubernetes и Compute он тратится.
  Грант даётся, только если карта привязана при создании платёжного аккаунта.
- Платно: мастер кластера (пока кластер запущен), ноды (vCPU, RAM, диски), балансировщик и публичные IP.
  Посчитать заранее: калькулятор на yandex.cloud/ru/prices. Пока не нужно — уменьшить группу нод до 0 и
  остановить кластер (`yc managed-kubernetes cluster stop rsoi`); диски и IP оплачиваются и в остановленном виде.
  После сдачи — удалить всё (раздел «Удаление»).

## 1. Инструменты

```bash
# yc CLI
curl -sSL https://storage.yandexcloud.net/yandexcloud-yc/install.sh | bash
exec -l $SHELL
yc init                     # вход через браузер, выбрать облако и каталог (folder), зону ru-central1-a

sudo apt-get install -y jq
# kubectl и helm — по официальным инструкциям:
#   https://kubernetes.io/docs/tasks/tools/install-kubectl-linux/
#   https://helm.sh/docs/intro/install/
```

## 2. Сеть, сервисный аккаунт, роли

```bash
FOLDER_ID=$(yc config get folder-id)

yc vpc network create --name rsoi-net
SUBNET_ID=$(yc vpc subnet create --name rsoi-subnet-a --zone ru-central1-a \
  --network-name rsoi-net --range 10.1.0.0/16 --format json | jq -r .id)

# Один сервисный аккаунт и для ресурсов кластера, и для нод.
SA_ID=$(yc iam service-account create --name rsoi-k8s --format json | jq -r .id)
for role in k8s.clusters.agent vpc.publicAdmin load-balancer.admin container-registry.images.puller; do
  yc resource-manager folder add-access-binding "$FOLDER_ID" --role "$role" --subject "serviceAccount:$SA_ID"
done
```

Зачем роли: `k8s.clusters.agent` — ноды и диски (в том числе диск Postgres), `vpc.publicAdmin` — публичные
адреса, `load-balancer.admin` — внешний балансировщик для Service типа LoadBalancer (Traefik).
Без `load-balancer.admin` у Traefik не появится EXTERNAL-IP. `container-registry.images.puller` нужен только
для Yandex Container Registry; кластер его ждёт от сервисного аккаунта нод.

## 3. Группы безопасности

Всё, что не разрешено, заблокировано. Диапазоны подов и сервисов (`10.96.0.0/16`, `10.112.0.0/16`)
должны совпадать с параметрами кластера в шаге 4.

```bash
# Мастер <-> ноды, health checks балансировщика.
SG_MAIN=$(yc vpc security-group create --name rsoi-k8s-main --network-name rsoi-net --format json \
  --rule "description=healthchecks,direction=ingress,protocol=tcp,from-port=0,to-port=65535,predefined=loadbalancer_healthchecks" \
  --rule "description=master-nodes,direction=ingress,protocol=any,from-port=0,to-port=65535,predefined=self_security_group" \
  --rule "description=icmp,direction=ingress,protocol=icmp,v4-cidrs=[10.0.0.0/8,172.16.0.0/12,192.168.0.0/16]" \
  --rule "description=master-nodes-out,direction=egress,protocol=any,from-port=0,to-port=65535,predefined=self_security_group" \
  | jq -r .id)

# Ноды: трафик подов и сервисов, выход в интернет (Docker Hub), NodePort для балансировщика.
SG_NODES=$(yc vpc security-group create --name rsoi-k8s-nodes --network-name rsoi-net --format json \
  --rule "description=pods-services,direction=ingress,protocol=any,from-port=0,to-port=65535,v4-cidrs=[10.96.0.0/16,10.112.0.0/16]" \
  --rule "description=nodeports,direction=ingress,protocol=tcp,from-port=30000,to-port=32767,v4-cidrs=[0.0.0.0/0]" \
  --rule "description=internet,direction=egress,protocol=any,from-port=0,to-port=65535,v4-cidrs=[0.0.0.0/0]" \
  | jq -r .id)

# API кластера. Открыт в интернет, потому что CI ходит из GitHub Actions с разных адресов
# (доступ всё равно только по токену). Можно сузить до своего IP, но тогда CI не задеплоит.
SG_API=$(yc vpc security-group create --name rsoi-k8s-api --network-name rsoi-net --format json \
  --rule "description=api-443,direction=ingress,protocol=tcp,from-port=443,to-port=443,v4-cidrs=[0.0.0.0/0]" \
  --rule "description=api-6443,direction=ingress,protocol=tcp,from-port=6443,to-port=6443,v4-cidrs=[0.0.0.0/0]" \
  --rule "description=to-pods,direction=egress,protocol=any,from-port=0,to-port=65535,v4-cidrs=[10.96.0.0/16]" \
  --rule "description=ntp,direction=egress,protocol=udp,from-port=123,to-port=123,v4-cidrs=[0.0.0.0/0]" \
  | jq -r .id)

echo "$SG_MAIN $SG_NODES $SG_API"   # все три должны быть непустыми
```

## 4. Кластер

Создаётся 5–10 минут.

```bash
yc managed-kubernetes cluster create \
  --name rsoi \
  --network-name rsoi-net \
  --master-location zone=ru-central1-a,subnet-id="$SUBNET_ID" \
  --public-ip \
  --release-channel regular \
  --cluster-ipv4-range 10.96.0.0/16 \
  --service-ipv4-range 10.112.0.0/16 \
  --security-group-ids "$SG_MAIN,$SG_API" \
  --service-account-id "$SA_ID" \
  --node-service-account-id "$SA_ID"
```

## 5. Группа нод

Одна нода на 2 vCPU (50%) / 8 GB: хватает на 4 сервиса, Postgres и Traefik. `ipv4-address=nat` даёт
ноде публичный IP — без него она не скачает образы из Docker Hub. Диск ноды — минимум 30 GB.

Квоты нового аккаунта на зону — 2 vCPU и 20 GB HDD, а этого не хватит даже на одну ноду
(`RESOURCE_EXHAUSTED: limit on total size of network-hdd disks exceeded`). Перед созданием группы нужно
запросить увеличение в консоли («Квоты» → Compute Cloud) для ru-central1-a: HDD от 40 GB (нода + диск
Postgres), vCPU 4. Текущие значения: `yc quota-manager quota-limit list --service compute
--resource-type resource-manager.cloud --resource-id $(yc config get cloud-id)`.

```bash
yc managed-kubernetes node-group create \
  --name rsoi-nodes \
  --cluster-name rsoi \
  --fixed-size 1 \
  --platform-id standard-v3 \
  --cores 2 --core-fraction 50 --memory 8 \
  --disk-type network-hdd --disk-size 30 \
  --container-runtime containerd \
  --location zone=ru-central1-a \
  --network-interface subnets="$SUBNET_ID",ipv4-address=nat,security-group-ids=["$SG_MAIN","$SG_NODES"]
```

Дешевле с `--preemptible` (прерываемые ВМ), но такие ноды перезапускаются минимум раз в сутки,
и прогон тестов может попасть на перезапуск.

## 6. kubeconfig и проверка

```bash
yc managed-kubernetes cluster get-credentials rsoi --external
kubectl get nodes            # нода Ready
kubectl get storageclass     # есть класс с пометкой (default)
```

Дальше — [deploy.md](deploy.md), начиная с шага 2 (Traefik). EXTERNAL-IP у сервиса Traefik —
это адрес Network Load Balancer, его и указывать в `GATEWAY_URL` (`http://<IP>`).

## Если что-то не так

- `kubectl get svc -n traefik` долго показывает `<pending>`: у сервисного аккаунта нет `load-balancer.admin`
  (`kubectl describe svc -n traefik traefik` покажет ошибку).
- Поды в `ImagePullBackOff`: `kubectl describe pod <под> -n test`. Если нет доступа к Docker Hub — проверить
  публичные IP у нод и исходящее правило в `rsoi-k8s-nodes`. Если `429 Too Many Requests` — лимит Docker Hub
  для анонимных скачиваний (100 за 6 часов на IP), подождать.
- Балансировщик есть, но `curl http://<IP>` висит: проверить правила `healthchecks` и `nodeports`.
- `kubectl` из CI не подключается: правило `api-443` в `rsoi-k8s-api`.

## Удаление

```bash
helm uninstall -n test gateway loyalty payment reservation postgres
helm uninstall -n traefik traefik          # удалит балансировщик
kubectl delete pvc -n test --all           # удалит диск Postgres
yc managed-kubernetes cluster delete rsoi  # вместе с группой нод
yc vpc security-group delete rsoi-k8s-main rsoi-k8s-nodes rsoi-k8s-api
yc vpc subnet delete rsoi-subnet-a
yc vpc network delete rsoi-net
yc iam service-account delete rsoi-k8s
```

## Источники

- [Быстрый старт Managed Service for Kubernetes](https://yandex.cloud/ru/docs/managed-kubernetes/quickstart)
- [Создание кластера](https://yandex.cloud/ru/docs/managed-kubernetes/operations/kubernetes-cluster/kubernetes-cluster-create),
  [группы нод](https://yandex.cloud/ru/docs/managed-kubernetes/operations/node-group/node-group-create)
- [Группы безопасности](https://yandex.cloud/ru/docs/managed-kubernetes/operations/connect/security-groups)
- [Service типа LoadBalancer и роли](https://yandex.cloud/ru/docs/managed-kubernetes/operations/create-load-balancer),
  [роли сервиса](https://yandex.cloud/ru/docs/managed-kubernetes/security/)
- [Статический kubeconfig для CI](https://yandex.cloud/ru/docs/managed-kubernetes/operations/connect/create-static-conf)
- [Стартовый грант](https://yandex.cloud/ru/docs/getting-started/usage-grant)
