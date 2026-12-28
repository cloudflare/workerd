# Kubernetes

This guide shows you how to run a workerd cluster on GKE (Google Cloud)
with a GCS bucket, on EKS (Amazon AWS) with an S3 bucket, or on AKS
(Microsoft Azure) with an Azure Blob Storage container. The pods get
bucket access through the cloud's workload identity. On GKE and EKS, a
cloud load balancer terminates TLS. On AKS, a gateway in the cluster
terminates TLS.

Clustering is experimental, and its settings can change between versions.
For each setting, see [Run a cluster](cluster.md).

To try clustering on a local Kubernetes cluster first, use the
[Kubernetes sample](https://github.com/cloudflare/workerd/tree/main/samples/kubernetes),
which runs an in-cluster stand-in for the bucket.

## Before you begin

To follow this guide, you need the following:

- A Kubernetes cluster that `kubectl` uses.
- A [built Worker](configuration.md#cloudflare-build-output), such as the
  [counter built with the Cloudflare CLI](configuration.md#typescript).
  The image doesn't include esbuild.
- Docker with BuildKit, `kubectl`, OpenSSL, and curl.
- On GKE, the Google Cloud CLI (`gcloud`) and a Google Cloud project.
- On EKS, the AWS CLI version 2 and an AWS account.
- On AKS, the Azure CLI (`az`), Helm, and an Azure subscription.
- A domain name whose DNS records you can change, for the load balancer's
  TLS certificate.

The Kubernetes cluster needs the features in the following table. Pod
addresses must be private, because workerd refuses a public cluster
address: IPv4 in 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16, or
100.64.0.0/10, or IPv6 in fc00::/7. A GKE pod range in 240.0.0.0/4 and EKS
with IPv6 pods don't work. The cluster must enforce NetworkPolicy, because
traffic on port 7000 isn't encrypted.

| Requirement | GKE | EKS | AKS |
| --- | --- | --- | --- |
| Pod addresses | VPC-native cluster with a private pod range | The VPC CNI assigns VPC addresses | Azure CNI Overlay, with a private pod range |
| NetworkPolicy | GKE Dataplane V2 | EKS Auto Mode with its network policy controller turned on | Azure CNI powered by Cilium |
| Workload identity | Workload Identity Federation for GKE | EKS Pod Identity | AKS Workload Identity, with the OIDC issuer |
| Gateway API | The GKE Gateway controller, standard channel | EKS Auto Mode with the Gateway API turned on | The managed Gateway API CRDs and the Gateway API implementation of the application routing add-on |

On EKS, this guide uses Auto Mode, which runs the nodes, the network
policy agent, the Pod Identity agent, and the load balancer controller.

## Choose names

Set the shell variables that the commands use:

```sh
export BUCKET=my-cluster-data    # Bucket names are global.
export PREFIX=demo               # Unique for each cluster in the bucket.
export HOSTNAME=app.example.com
```

On GKE, also set the following:

```sh
export PROJECT_ID=my-project
export REGION=us-central1
export REGISTRY=$REGION-docker.pkg.dev/$PROJECT_ID/workerd
```

On EKS, also set the following:

```sh
export ACCOUNT_ID=$(aws sts get-caller-identity --query Account --output text)
export REGION=us-west-2
export CLUSTER=my-cluster
export REGISTRY=$ACCOUNT_ID.dkr.ecr.$REGION.amazonaws.com
```

On AKS, also set the following. `BUCKET` is the name of the container in
the storage account, and the storage account name is global:

```sh
export RESOURCE_GROUP=my-group
export LOCATION=westus2
export CLUSTER=my-cluster
export STORAGE_ACCOUNT=myclusterdata  # 3 to 24 lowercase letters and digits.
export ACR=myclusterimages            # 5 to 50 letters and digits. Global.
export REGISTRY=$ACR.azurecr.io
export DNS_LABEL=my-cluster-app       # Unique in the region.
```

## Create the cluster

On GKE and EKS, use a cluster that has the features in
[Before you begin](#before-you-begin). On AKS, you can create a cluster
with the commands in this section.

### AKS (Microsoft Azure): Create a cluster

Create a resource group, a container registry for the app image, and a
cluster that has the features in the table. `--attach-acr` lets the
cluster's nodes pull from the registry:

```sh
az group create --name $RESOURCE_GROUP --location $LOCATION
az acr create --resource-group $RESOURCE_GROUP --name $ACR --sku Basic
az aks create --resource-group $RESOURCE_GROUP --name $CLUSTER \
  --location $LOCATION --node-count 3 --zones 1 2 3 \
  --network-plugin azure --network-plugin-mode overlay \
  --network-dataplane cilium --network-policy cilium \
  --enable-oidc-issuer --enable-workload-identity \
  --enable-gateway-api --enable-app-routing-istio --attach-acr $ACR
az aks get-credentials --resource-group $RESOURCE_GROUP --name $CLUSTER
```

In a region without availability zones, omit `--zones`. To choose the VM
size of the nodes, add `--node-vm-size`.

To use a cluster that you have, do the following:

1. Make sure that the cluster uses Azure CNI Overlay and the Cilium data
   plane. To change the IP address mode or the data plane, see
   [Update Azure CNI IPAM mode and data plane](https://learn.microsoft.com/azure/aks/update-azure-cni).

1. Create the registry, turn on the other features, and attach the
   registry:

   ```sh
   az acr create --resource-group $RESOURCE_GROUP --name $ACR --sku Basic
   az aks update --resource-group $RESOURCE_GROUP --name $CLUSTER \
     --enable-oidc-issuer --enable-workload-identity
   az aks update --resource-group $RESOURCE_GROUP --name $CLUSTER \
     --enable-gateway-api --enable-app-routing-istio
   az aks update --resource-group $RESOURCE_GROUP --name $CLUSTER \
     --attach-acr $ACR
   ```

## Build and push the app image

Build an image that contains your project:

1. In your project's directory, create a file named `Dockerfile` with the
   following content:

   ```dockerfile
   FROM docker.io/cloudflare/workerd:latest
   COPY .cloudflare/output/ /app/.cloudflare/output/
   ```

   To keep every pod on the same workerd version, use a release tag in
   place of `latest`.

1. Create a file named `.dockerignore` that keeps local state and local
   secrets out of the image:

   ```none
   .cloudflare/state
   .wrangler
   node_modules
   .git
   .dev.vars*
   .env*
   ```

   Anyone who can pull the image can read every file in it, so add any
   other secret files too.

1. Create a repository for the image.

   On GKE, create an Artifact Registry repository:

   ```sh
   gcloud artifacts repositories create workerd --project=$PROJECT_ID \
     --location=$REGION --repository-format=docker
   ```

   On EKS, create an Amazon ECR repository:

   ```sh
   aws ecr create-repository --region $REGION --repository-name app \
     --image-tag-mutability IMMUTABLE
   ```

   On AKS, use the registry from
   [AKS (Microsoft Azure): Create a cluster](#aks-microsoft-azure-create-a-cluster).
   It creates the repository when you push the image.

1. Build the image for the architecture of your nodes, and push it with a
   tag that names the version of your project, such as its Git commit:

   ```sh
   export IMAGE=$REGISTRY/app:$(git rev-parse --short HEAD)
   docker buildx build --platform linux/amd64 --tag $IMAGE --push .
   ```

   Before you push to Artifact Registry, run
   `gcloud auth configure-docker $REGION-docker.pkg.dev`. Before you push
   to Amazon ECR, sign in to the registry:

   ```sh
   aws ecr get-login-password --region $REGION |
     docker login --username AWS --password-stdin $REGISTRY
   ```

   Before you push to Azure Container Registry, run
   `az acr login --name $ACR`.

   The workerd image supports `linux/amd64` and `linux/arm64`.

Use a new tag for every build: with `imagePullPolicy: IfNotPresent`, a
node keeps the image that it already has for a tag.

## Create the bucket

Each pod renews its lease in the bucket every few seconds, so turn off
object versioning and soft delete, or the bucket keeps every replaced
object.

On GKE, run the following command:

```sh
gcloud storage buckets create gs://$BUCKET --project=$PROJECT_ID \
  --location=$REGION --uniform-bucket-level-access \
  --public-access-prevention --soft-delete-duration=0
```

On EKS, run the following command, and omit
`--create-bucket-configuration` in `us-east-1`:

```sh
aws s3api create-bucket --bucket $BUCKET --region $REGION \
  --create-bucket-configuration LocationConstraint=$REGION
```

On AKS, create a storage account that accepts no Shared Key requests, and
a container in it. In a region without availability zones, change
`--sku Standard_ZRS` to `--sku Standard_LRS`:

```sh
az storage account create --resource-group $RESOURCE_GROUP \
  --name $STORAGE_ACCOUNT --location $LOCATION --sku Standard_ZRS \
  --kind StorageV2 --min-tls-version TLS1_2 \
  --allow-blob-public-access false --allow-shared-key-access false
az storage account blob-service-properties update \
  --resource-group $RESOURCE_GROUP --account-name $STORAGE_ACCOUNT \
  --enable-versioning false --enable-delete-retention false \
  --enable-container-delete-retention false
az storage container-rm create --resource-group $RESOURCE_GROUP \
  --storage-account $STORAGE_ACCOUNT --name $BUCKET
```

New buckets have versioning turned off and block public access. On AKS,
the commands above turn off public access, versioning, and soft delete.
The bucket must apply conditional writes; each pod checks this when it
starts. On GKE, use a `gs://` URL, because the S3-compatible API of GCS
ignores the conditions. On AKS, use an `az://` URL. Blob Storage applies
the conditions.

## Give the pods access to the bucket

The pods run as the Kubernetes service account `workerd` in the namespace
`default`. Give it access to the bucket, and to nothing else.

### GKE (Google Cloud): Use Workload Identity Federation

To give the pods access, do the following:

1. Create a Google service account for the pods:

   ```sh
   gcloud iam service-accounts create workerd-pods --project=$PROJECT_ID
   export GSA=workerd-pods@$PROJECT_ID.iam.gserviceaccount.com
   ```

1. Let the service account manage the bucket's objects:

   ```sh
   gcloud storage buckets add-iam-policy-binding gs://$BUCKET \
     --member=serviceAccount:$GSA --role=roles/storage.objectAdmin
   ```

1. Let the Kubernetes service account act as the Google service account:

   ```sh
   gcloud iam service-accounts add-iam-policy-binding $GSA \
     --role=roles/iam.workloadIdentityUser \
     --member="serviceAccount:$PROJECT_ID.svc.id.goog[default/workerd]"
   ```

1. Create the Kubernetes service account with an annotation that names the
   Google service account:

   ```sh
   kubectl create serviceaccount workerd
   kubectl annotate serviceaccount workerd \
     iam.gke.io/gcp-service-account=$GSA
   ```

workerd gets tokens from the GKE metadata server, which the node pool
must use. That's the default with Workload Identity Federation for GKE.

### EKS (Amazon AWS): Use EKS Pod Identity

To give the pods access, do the following:

1. Create an IAM role that EKS Pod Identity can assume:

   ```sh
   aws iam create-role --role-name workerd-pods \
     --assume-role-policy-document '{
       "Version": "2012-10-17",
       "Statement": [{
         "Effect": "Allow",
         "Principal": {"Service": "pods.eks.amazonaws.com"},
         "Action": ["sts:AssumeRole", "sts:TagSession"]
       }]
     }'
   ```

1. Let the role list the bucket and read, write, and delete its objects:

   ```sh
   aws iam put-role-policy --role-name workerd-pods \
     --policy-name cluster-data --policy-document '{
       "Version": "2012-10-17",
       "Statement": [
         {"Effect": "Allow", "Action": "s3:ListBucket",
          "Resource": "arn:aws:s3:::'$BUCKET'"},
         {"Effect": "Allow",
          "Action": ["s3:GetObject", "s3:PutObject", "s3:DeleteObject"],
          "Resource": "arn:aws:s3:::'$BUCKET'/*"}
       ]
     }'
   ```

1. Associate the role with the Kubernetes service account:

   ```sh
   aws eks create-pod-identity-association --region $REGION \
     --cluster-name $CLUSTER --namespace default --service-account workerd \
     --role-arn arn:aws:iam::$ACCOUNT_ID:role/workerd-pods
   ```

1. Create the Kubernetes service account. It needs no annotation:

   ```sh
   kubectl create serviceaccount workerd
   ```

EKS gives a pod the role's credentials when the pod is created, so create
the pods after the association. workerd gets the role's temporary keys and
replaces them before they expire. Don't set `AWS_ACCESS_KEY_ID` or
`AWS_CREDENTIALS_FILE`: they take precedence. Without Auto Mode, first
install the agent with
`aws eks create-addon --cluster-name $CLUSTER --addon-name eks-pod-identity-agent`.

### AKS (Microsoft Azure): Use AKS Workload Identity

To give the pods access, do the following:

1. Create a managed identity for the pods:

   ```sh
   az identity create --resource-group $RESOURCE_GROUP --name workerd-pods
   export CLIENT_ID=$(az identity show --resource-group $RESOURCE_GROUP \
     --name workerd-pods --query clientId --output tsv)
   export PRINCIPAL_ID=$(az identity show --resource-group $RESOURCE_GROUP \
     --name workerd-pods --query principalId --output tsv)
   ```

1. Let the identity read, write, list, and delete the container's blobs.
   The role covers the whole container, so give each cluster its own
   container rather than a prefix in a shared one:

   ```sh
   export CONTAINER_ID=$(az storage account show \
     --resource-group $RESOURCE_GROUP --name $STORAGE_ACCOUNT \
     --query id --output tsv)/blobServices/default/containers/$BUCKET
   az role assignment create --assignee-object-id $PRINCIPAL_ID \
     --assignee-principal-type ServicePrincipal \
     --role "Storage Blob Data Contributor" --scope $CONTAINER_ID
   ```

1. Let the Kubernetes service account act as the identity:

   ```sh
   export ISSUER=$(az aks show --resource-group $RESOURCE_GROUP \
     --name $CLUSTER --query oidcIssuerProfile.issuerUrl --output tsv)
   az identity federated-credential create --resource-group $RESOURCE_GROUP \
     --identity-name workerd-pods --name workerd --issuer $ISSUER \
     --subject system:serviceaccount:default:workerd \
     --audiences api://AzureADTokenExchange
   ```

1. Create the Kubernetes service account with an annotation that names the
   identity:

   ```sh
   kubectl create serviceaccount workerd
   kubectl annotate serviceaccount workerd \
     azure.workload.identity/client-id=$CLIENT_ID
   ```

The pods also need the label `azure.workload.identity/use: "true"`, as
[AKS (Microsoft Azure): Add the bucket settings](#aks-microsoft-azure-add-the-bucket-settings)
shows. For a pod with this label, the AKS Workload Identity webhook adds a
token file and the variables `AZURE_CLIENT_ID`, `AZURE_TENANT_ID`,
`AZURE_FEDERATED_TOKEN_FILE`, and `AZURE_AUTHORITY_HOST`. workerd uses
them to get Microsoft Entra ID tokens for Azure Storage. It replaces each
token before it expires. It does not use the managed identity of a VM.
Do not set `AZURE_STORAGE_KEY`: a Shared Key takes precedence.

A new role assignment or federated credential can take some minutes to
apply. Until then, a pod exits when it starts, and Kubernetes restarts it.
Before the role assignment applies, Blob Storage refuses the requests with
a 403 error. Before the federated credential applies, Microsoft Entra ID
refuses the token with an `AADSTS` error.

## Create the cluster key

Every pod needs the same cluster key. Create it as a Secret:

```sh
kubectl create secret generic workerd-cluster \
  --from-literal=key="$(openssl rand -hex 32)"
```

Keep the key out of source control: anyone who has it and can reach port
7000 can call every service in a pod.

## Deploy the pods

The manifest is the same on GKE, EKS, and AKS, except for the bucket
settings.
To deploy the pods, do the following:

1. Create a file named `workerd.yaml` with the following content:

   ```yaml
   apiVersion: apps/v1
   kind: Deployment
   metadata:
     name: workerd
   spec:
     replicas: 3
     selector:
       matchLabels:
         app: workerd
     minReadySeconds: 10
     strategy:
       type: RollingUpdate
       rollingUpdate:
         maxSurge: 1
         maxUnavailable: 0
     template:
       metadata:
         labels:
           app: workerd
       spec:
         serviceAccountName: workerd
         automountServiceAccountToken: false
         terminationGracePeriodSeconds: 40
         securityContext:
           runAsNonRoot: true
           runAsUser: 65532
           runAsGroup: 65532
           fsGroup: 65532
           seccompProfile:
             type: RuntimeDefault
         topologySpreadConstraints:
           - maxSkew: 1
             topologyKey: kubernetes.io/hostname
             whenUnsatisfiable: ScheduleAnyway
             labelSelector:
               matchLabels:
                 app: workerd
         containers:
           - name: workerd
             image: IMAGE
             imagePullPolicy: IfNotPresent
             args:
               - --experimental
               - --cluster-addr=$(POD_IP):7000
               - --data-dir=/data
             ports:
               - name: http
                 containerPort: 8787
               - name: cluster
                 containerPort: 7000
             securityContext:
               allowPrivilegeEscalation: false
               readOnlyRootFilesystem: true
               capabilities:
                 drop: [ALL]
             resources:
               requests:
                 cpu: 250m
                 memory: 256Mi
               limits:
                 memory: 512Mi
             env:
               - name: POD_IP
                 valueFrom:
                   fieldRef:
                     fieldPath: status.podIP
               - name: WORKERD_CLUSTER_KEY_FILE
                 value: /etc/workerd-cluster/key
               - name: WORKERD_SHUTDOWN_DELAY_MS
                 value: "20000"
               - name: WORKERD_CLUSTER_STOP_TIMEOUT_MS
                 value: "8000"
             readinessProbe:
               httpGet:
                 path: /ready
                 port: cluster
               periodSeconds: 2
             volumeMounts:
               - name: data
                 mountPath: /data
               - name: cluster-key
                 mountPath: /etc/workerd-cluster
                 readOnly: true
         volumes:
           - name: data
             emptyDir: {}
           - name: cluster-key
             secret:
               secretName: workerd-cluster
   ---
   apiVersion: policy/v1
   kind: PodDisruptionBudget
   metadata:
     name: workerd
   spec:
     maxUnavailable: 1
     selector:
       matchLabels:
         app: workerd
   ---
   apiVersion: v1
   kind: Service
   metadata:
     name: workerd
   spec:
     selector:
       app: workerd
     ports:
       - name: http
         port: 80
         targetPort: http
   ---
   apiVersion: networking.k8s.io/v1
   kind: NetworkPolicy
   metadata:
     name: workerd-cluster-port
   spec:
     podSelector:
       matchLabels:
         app: workerd
     policyTypes:
       - Ingress
     ingress:
       - ports:
           - port: 8787
       - from:
           - podSelector:
               matchLabels:
                 app: workerd
         ports:
           - port: 7000
   ```

   Replace `IMAGE` with the value of `$IMAGE` from
   [Build and push the app image](#build-and-push-the-app-image).

1. Add the bucket settings for your cloud, as the next sections describe.

1. Apply the manifest, and wait for the rollout:

   ```sh
   kubectl apply -f workerd.yaml
   kubectl rollout status deployment/workerd
   ```

The manifest requests `250m` of CPU and `256Mi` of memory with a `512Mi`
memory limit so three pods fit on a small cluster. Always set
`resources.limits.memory` (at least `256Mi`; `512Mi` or higher for
production headroom) and leave room for all the
[Worker isolates](services/workers.md#memory-limits) in the container and
for workerd itself.

On Linux, workerd reads the container and each visible parent cgroup with
a finite memory limit at startup:

- **Cgroup-aware sizing.** In all modes, workerd derives effective
  parallelism from `min(cgroup CPU limit, cgroup memory limit / 256 MiB)`
  (clamped to `1..=64`) and sets V8's background thread pool to
  `(effective - 1).clamp(1, 16)` rather than sizing from host CPUs. In
  cluster mode, multithreading is enabled automatically
  (`--multithreaded=auto`, the default; pass `--multithreaded=off` to opt
  out): workerd uses that same effective count for its worker thread pool
  and scales its per-loop isolate cache to the cgroup memory limit (up to
  1,024 isolates per process). On pods with fewer than 2 CPUs or a memory
  limit below `512Mi`, workerd runs single-threaded so small pods do not
  thrash CFS quotas or exhaust memory. Because container CPU parallelism
  floors fractional limits (`1500m` resolves to 1, `2500m` to 2), use whole
  CPU counts (`2`, `4`, `7`, ...) when setting `resources.limits.cpu`.
- **Memory pressure warnings.** Once a second, workerd checks whether any
  group's working set (memory usage minus inactive file pages) has reached
  90% of that group's limit and logs a warning at most once a minute. The
  watcher itself does not lower per-isolate memory limits or reactively
  evict active Workers; a sudden allocation spike can still cause Linux to
  kill the process before workerd warns.

For production workloads, size pods to your traffic and node shape:

- **Small pods** (`<= 1` CPU, `256Mi`–`512Mi` memory): run single-threaded;
  good for low-traffic workloads or fine-grained isolation.
- **Medium pods** (`2`–`4` CPUs, `1Gi`–`4Gi` memory, `requests == limits`
  for Guaranteed QoS): balanced default for dense bin-packing and low tail
  latency.
- **Large pods (~45% or ~90% of a node):** Two pods per node at ~45% of
  node allocatable resources (for example, `7` CPUs and `26Gi` on a
  16-core / 64 GiB node) keep blast radius to half a node and give two
  independent V8 4 GiB shared pointer-compression cages per node; rolling
  updates with `maxSurge: 1` still need unallocated capacity for one full
  replacement pod somewhere in the cluster (or `maxUnavailable: 1` where
  acceptable). One pod per node at ~90% (for example, `14` CPUs and `52Gi`)
  maximizes single-pod capacity while leaving ~10% for node daemons, and
  likewise requires spare node capacity (or `maxUnavailable: 1`) during
  rollouts.
  Because V8 caps JavaScript heap at 4 GiB per process, memory above a few
  gigabytes serves native buffers, SQLite caches, and connections; run
  multiple pods per node if you need more total JS heap.
- **Horizontal Pod Autoscaler (HPA):** Keep `requests.cpu` aligned with
  steady-state CPU capacity so CPU utilization targets (such as 60–70%)
  trigger scale-out. A single-threaded pod can use at most ~1 core even if
  `requests.cpu` is higher; in cluster mode with at least 2 CPUs and
  `512Mi` of memory limit, automatic multithreading saturates the pod's
  requested cores and hands off Durable Objects during scale-down.

After SIGTERM, a pod keeps serving for `WORKERD_SHUTDOWN_DELAY_MS` while
the load balancer stops sending it requests, and then hands its Durable
Objects to the other pods within `WORKERD_CLUSTER_STOP_TIMEOUT_MS`. If you
change either, keep `terminationGracePeriodSeconds` longer than both
together.

### GKE (Google Cloud): Add the bucket settings

In `workerd.yaml`, add the following variable to the `env` list of the
`workerd` container:

```yaml
- name: WORKERD_CLUSTER_BUCKET
  value: gs://BUCKET/PREFIX
```

Replace `BUCKET` and `PREFIX` with the values of `$BUCKET` and `$PREFIX`.

### EKS (Amazon AWS): Add the bucket settings

The pods need the bucket settings and a scheduling rule for Auto Mode. To
add them, do the following:

1. In `workerd.yaml`, add the following variables to the `env` list of the
   `workerd` container:

   ```yaml
   - name: WORKERD_CLUSTER_BUCKET
     value: s3://BUCKET/PREFIX
   - name: AWS_REGION
     value: REGION
   ```

   Replace `BUCKET`, `PREFIX`, and `REGION` with the values of `$BUCKET`,
   `$PREFIX`, and `$REGION`.

1. Replace the pod's `topologySpreadConstraints` with the following
   settings:

   ```yaml
   affinity:
     podAntiAffinity:
       requiredDuringSchedulingIgnoredDuringExecution:
         - topologyKey: kubernetes.io/hostname
           labelSelector:
             matchLabels:
               app: workerd
   topologySpreadConstraints:
     - maxSkew: 1
       topologyKey: topology.kubernetes.io/zone
       whenUnsatisfiable: ScheduleAnyway
       labelSelector:
         matchLabels:
           app: workerd
   ```

   Auto Mode otherwise packs every pod onto the first node that's ready,
   so one node failure stops the whole cluster.

1. Turn on NetworkPolicy enforcement. Auto Mode accepts NetworkPolicies but
   ignores them until you turn on its network policy controller:

   ```sh
   kubectl apply -f - <<'EOF'
   apiVersion: v1
   kind: ConfigMap
   metadata:
     name: amazon-vpc-cni
     namespace: kube-system
   data:
     enable-network-policy-controller: "true"
   EOF
   ```

   Without Auto Mode, set `enableNetworkPolicy` to `"true"` in the Amazon
   VPC CNI add-on configuration.

### AKS (Microsoft Azure): Add the bucket settings

The pods need the bucket settings and the AKS Workload Identity label.
To add them, do the following:

1. In `workerd.yaml`, add the following variables to the `env` list of the
   `workerd` container:

   ```yaml
   - name: WORKERD_CLUSTER_BUCKET
     value: az://BUCKET/PREFIX
   - name: AZURE_STORAGE_ACCOUNT
     value: STORAGE_ACCOUNT
   ```

   Replace `BUCKET`, `PREFIX`, and `STORAGE_ACCOUNT` with the values of
   `$BUCKET`, `$PREFIX`, and `$STORAGE_ACCOUNT`.

1. Add the following label to the pod template's `labels`, next to
   `app: workerd`:

   ```yaml
   azure.workload.identity/use: "true"
   ```

## Expose the app

A Gateway creates a cloud load balancer, and an HTTPRoute sends requests
for your host name to the pods. On GKE and EKS, the load balancer
health-checks `GET /` on port 8787, so your app must return 200 for it.
On AKS, the gateway sends requests only to the pods that are ready.

### GKE (Google Cloud): Create a Gateway

The Gateway is a global external Application Load Balancer with a
certificate from Certificate Manager. To create it, do the following:

1. Reserve a global static IP address, and point your host name's DNS A
   record at it:

   ```sh
   gcloud compute addresses create workerd-gateway --project=$PROJECT_ID \
     --global
   gcloud compute addresses describe workerd-gateway --project=$PROJECT_ID \
     --global --format='value(address)'
   ```

1. Create a Google-managed certificate for your host name and a
   certificate map that serves it. For the steps, see
   [Deploy a global external Application Load Balancer with Certificate Manager](https://cloud.google.com/certificate-manager/docs/deploy-google-managed-dns-auth).
   This guide names the certificate map `workerd-certmap`.

1. Create a file named `gateway.yaml` with the following content:

   ```yaml
   apiVersion: gateway.networking.k8s.io/v1
   kind: Gateway
   metadata:
     name: workerd
     annotations:
       networking.gke.io/certmap: workerd-certmap
   spec:
     gatewayClassName: gke-l7-global-external-managed
     addresses:
       - type: NamedAddress
         value: workerd-gateway
     listeners:
       - name: https
         protocol: HTTPS
         port: 443
       - name: http
         protocol: HTTP
         port: 80
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: HTTPRoute
   metadata:
     name: workerd-http-redirect
   spec:
     parentRefs:
       - name: workerd
         sectionName: http
     rules:
       - filters:
           - type: RequestRedirect
             requestRedirect:
               scheme: https
               statusCode: 301
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: HTTPRoute
   metadata:
     name: workerd
   spec:
     parentRefs:
       - name: workerd
         sectionName: https
     hostnames:
       - HOSTNAME
     rules:
       - backendRefs:
           - name: workerd
             port: 80
   ```

   Replace `HOSTNAME` with the value of `$HOSTNAME`.

1. Apply the manifest, and wait for the load balancer:

   ```sh
   kubectl apply -f gateway.yaml
   kubectl wait --for=condition=Programmed --timeout=15m gateway/workerd
   ```

   The load balancer takes several minutes to start.

### EKS (Amazon AWS): Create a Gateway

The Gateway is an internet-facing Application Load Balancer (ALB) with a
certificate from AWS Certificate Manager (ACM). To create it, do the
following:

1. Turn on the Gateway API for the cluster:

   ```sh
   aws eks update-cluster-config --region $REGION --name $CLUSTER \
     --kubernetes-network-config '{"elasticLoadBalancing":{"enabled":true,"gatewayApi":{"crds":{"managed":true}}}}'
   ```

1. Check that the cluster's public subnets have the tag
   `kubernetes.io/role/elb` with the value `1`. EKS puts the load balancer
   in these subnets.

1. Request a certificate for your host name, and validate it with DNS:

   ```sh
   aws acm request-certificate --region $REGION --domain-name $HOSTNAME \
     --validation-method DNS
   ```

   Create the validation record that `aws acm describe-certificate` shows,
   and wait until the certificate's status is `ISSUED`.

1. Create a file named `gateway.yaml` with the following content:

   ```yaml
   apiVersion: gateway.networking.k8s.io/v1
   kind: GatewayClass
   metadata:
     name: eks-auto-alb
   spec:
     controllerName: eks.amazonaws.com/gateway-alb
   ---
   apiVersion: gateway.k8s.aws/v1
   kind: LoadBalancerConfiguration
   metadata:
     name: workerd
   spec:
     scheme: internet-facing
     loadBalancerName: workerd
     listenerConfigurations:
       - protocolPort: HTTPS:443
         defaultCertificate: CERTIFICATE_ARN
         sslPolicy: ELBSecurityPolicy-TLS13-1-2-2021-06
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: Gateway
   metadata:
     name: workerd
   spec:
     gatewayClassName: eks-auto-alb
     infrastructure:
       parametersRef:
         group: gateway.k8s.aws
         kind: LoadBalancerConfiguration
         name: workerd
     listeners:
       - name: https
         protocol: HTTPS
         port: 443
       - name: http
         protocol: HTTP
         port: 80
   ---
   apiVersion: gateway.k8s.aws/v1
   kind: TargetGroupConfiguration
   metadata:
     name: workerd
   spec:
     targetReference:
       name: workerd
     defaultConfiguration:
       targetType: ip
       healthCheckConfig:
         healthCheckPath: /
         healthCheckProtocol: HTTP
         healthCheckInterval: 5
         healthCheckTimeout: 2
         healthyThresholdCount: 2
         unhealthyThresholdCount: 2
       targetGroupAttributes:
         - key: deregistration_delay.timeout_seconds
           value: "15"
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: HTTPRoute
   metadata:
     name: workerd-http-redirect
   spec:
     parentRefs:
       - name: workerd
         sectionName: http
     rules:
       - filters:
           - type: RequestRedirect
             requestRedirect:
               scheme: https
               statusCode: 301
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: HTTPRoute
   metadata:
     name: workerd
   spec:
     parentRefs:
       - name: workerd
         sectionName: https
     hostnames:
       - HOSTNAME
     rules:
       - backendRefs:
           - name: workerd
             port: 80
   ```

   Replace the following:

   - `CERTIFICATE_ARN`: the ARN of the certificate from the previous step
   - `HOSTNAME`: the value of `$HOSTNAME`


1. Label the namespace, so that a rollout stops an old pod only after the
   ALB sends requests to its replacement:

   ```sh
   kubectl label namespace default \
     eks.amazonaws.com/pod-readiness-gate-inject=enabled
   ```

1. Apply the manifest, and wait for the load balancer:

   ```sh
   kubectl apply -f gateway.yaml
   kubectl wait --for=condition=Programmed --timeout=15m gateway/workerd
   ```

1. Restart the pods, so that they get the readiness gate:

   ```sh
   kubectl rollout restart deployment/workerd
   kubectl rollout status deployment/workerd
   ```

1. Point your host name at the load balancer. Get the load balancer's DNS
   name:

   ```sh
   kubectl get gateway workerd -o jsonpath='{.status.addresses[0].value}'
   ```

   Create a CNAME record for your host name with this value as its target.
   If your zone is in Amazon Route 53, create an alias A record instead.

### AKS (Microsoft Azure): Create a Gateway

The Gateway is an Istio gateway of the application routing add-on, behind
an Azure load balancer. cert-manager gets a certificate for your host name
from Let's Encrypt, and renews it. To create the Gateway, do the following:

1. Install cert-manager, with its Gateway API support turned on:

   ```sh
   helm install cert-manager oci://quay.io/jetstack/charts/cert-manager \
     --version v1.21.3 --namespace cert-manager --create-namespace \
     --set crds.enabled=true --set config.gatewayAPI.enabled=true \
     --wait --timeout 5m
   ```

   The `--wait` option holds the command until the cert-manager webhook
   is ready. Without it, the next step can fail.

1. Create a file named `gateway.yaml` with the following content:

   ```yaml
   apiVersion: cert-manager.io/v1
   kind: Issuer
   metadata:
     name: letsencrypt
   spec:
     acme:
       server: https://acme-v02.api.letsencrypt.org/directory
       privateKeySecretRef:
         name: letsencrypt-account-key
       solvers:
         - http01:
             gatewayHTTPRoute:
               parentRefs:
                 - kind: Gateway
                   name: workerd
                   sectionName: http
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: Gateway
   metadata:
     name: workerd
     annotations:
       cert-manager.io/issuer: letsencrypt
   spec:
     gatewayClassName: approuting-istio
     infrastructure:
       annotations:
         service.beta.kubernetes.io/azure-dns-label-name: DNS_LABEL
     listeners:
       - name: https
         protocol: HTTPS
         port: 443
         hostname: HOSTNAME
         tls:
           mode: Terminate
           certificateRefs:
             - name: workerd-tls
       - name: http
         protocol: HTTP
         port: 80
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: HTTPRoute
   metadata:
     name: workerd-http-redirect
   spec:
     parentRefs:
       - name: workerd
         sectionName: http
     rules:
       - filters:
           - type: RequestRedirect
             requestRedirect:
               scheme: https
               statusCode: 301
   ---
   apiVersion: gateway.networking.k8s.io/v1
   kind: HTTPRoute
   metadata:
     name: workerd
   spec:
     parentRefs:
       - name: workerd
         sectionName: https
     hostnames:
       - HOSTNAME
     rules:
       - backendRefs:
           - name: workerd
             port: 80
   ```

   Replace `DNS_LABEL` and `HOSTNAME` with the values of `$DNS_LABEL` and
   `$HOSTNAME`.

1. Apply the manifest, and wait for the load balancer:

   ```sh
   kubectl apply -f gateway.yaml
   kubectl wait --for=condition=Programmed --timeout=15m gateway/workerd
   ```

1. Point your host name at the load balancer. Create a CNAME record for
   your host name with the target `$DNS_LABEL.$LOCATION.cloudapp.azure.com`.

1. Wait for the certificate:

   ```sh
   kubectl wait --for=condition=Ready --timeout=15m certificate/workerd-tls
   ```

   cert-manager gets the certificate when Let's Encrypt can reach your host
   name through the CNAME record.

AKS has no readiness gate for the gateway. The gateway gets each change to
the ready pods within seconds. During a rollout, `minReadySeconds` in
`workerd.yaml` keeps an old pod until its replacement is ready for 10
seconds.

## Verify the cluster

On AKS, the list command below needs a data role on the container, such
as Storage Blob Data Reader, even if you own the subscription. To give the
role to yourself, run the following command. The role can take some
minutes to apply:

```sh
az role assignment create --role "Storage Blob Data Reader" \
  --assignee-object-id $(az ad signed-in-user show --query id --output tsv) \
  --assignee-principal-type User --scope $CONTAINER_ID
```

Send a request to the app, and check that each pod has a record under
`v1/nodes/` in the bucket:

```sh
curl -s https://$HOSTNAME/
gcloud storage ls gs://$BUCKET/$PREFIX/v1/nodes/   # GKE
aws s3 ls s3://$BUCKET/$PREFIX/v1/nodes/           # EKS
az storage blob list --auth-mode login --account-name $STORAGE_ACCOUNT \
  --container-name $BUCKET --prefix $PREFIX/v1/nodes/ --output table  # AKS
```

## Roll out a new version

Build and push an image with a new tag, set the tag in `workerd.yaml`, and
run `kubectl apply -f workerd.yaml`. Old and new pods serve side by side
during a rollout, so keep each version compatible with the previous one;
see
[Roll out a new version](https://github.com/cloudflare/workerd/tree/main/samples/kubernetes#roll-out-a-new-version)
in the sample. While clustering is experimental, a rollout to a new
workerd version can fail requests between old and new pods.

## What's next

- [Run a cluster](cluster.md): every cluster setting, and how stops and
  failures work.
- [What workerd guarantees](guarantees.md): ownership, durability, and what
  the bucket must provide.
- [Security](security.md): what the bucket credentials and the cluster key
  allow.
