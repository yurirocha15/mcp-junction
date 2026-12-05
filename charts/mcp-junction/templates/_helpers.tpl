{{- define "mcp-junction.name" -}}
{{- default .Chart.Name .Values.nameOverride | trunc 63 | trimSuffix "-" }}
{{- end }}

{{- define "mcp-junction.fullname" -}}
{{- if .Values.fullnameOverride }}
{{- .Values.fullnameOverride | trunc 63 | trimSuffix "-" }}
{{- else }}
{{- $name := default .Chart.Name .Values.nameOverride }}
{{- if contains $name .Release.Name }}
{{- .Release.Name | trunc 63 | trimSuffix "-" }}
{{- else }}
{{- printf "%s-%s" .Release.Name $name | trunc 63 | trimSuffix "-" }}
{{- end }}
{{- end }}
{{- end }}

{{- define "mcp-junction.chart" -}}
{{- printf "%s-%s" .Chart.Name .Chart.Version | replace "+" "_" | trunc 63 | trimSuffix "-" }}
{{- end }}

{{- define "mcp-junction.selectorLabels" -}}
app.kubernetes.io/name: {{ include "mcp-junction.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
{{- end }}

{{- define "mcp-junction.labels" -}}
helm.sh/chart: {{ include "mcp-junction.chart" . }}
{{ include "mcp-junction.selectorLabels" . }}
app.kubernetes.io/version: {{ .Chart.AppVersion | quote }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
{{- end }}

{{- define "mcp-junction.serviceAccountName" -}}
{{- if .Values.serviceAccount.create }}
{{- default (include "mcp-junction.fullname" .) .Values.serviceAccount.name }}
{{- else }}
{{- default "default" .Values.serviceAccount.name }}
{{- end }}
{{- end }}

{{- define "mcp-junction.image" -}}
{{- if .Values.image.digest }}
{{- printf "%s@%s" .Values.image.repository .Values.image.digest }}
{{- else }}
{{- printf "%s:%s" .Values.image.repository (default .Chart.AppVersion .Values.image.tag) }}
{{- end }}
{{- end }}

{{/*
The configuration file: .Values.config with the pod's listen address and admin endpoint. Fails
when the gateway would refuse it for its address or for naming no server.
*/}}
{{- define "mcp-junction.config" -}}
{{- $config := deepCopy (default dict .Values.config) }}
{{- if not $config.upstreams }}
{{- fail "config.upstreams: name at least one MCP server for the gateway to serve" }}
{{- end }}
{{- $listen := default dict $config.listen }}
{{- if not (or $listen.insecure_bind (and $listen.tls $config.auth)) }}
{{- fail "config.listen: the pod listens on all its addresses, which the gateway allows with config.listen.tls and config.auth set, or with config.listen.insecure_bind: true (for example behind an ingress that terminates TLS, with config.auth set)" }}
{{- end }}
{{- $_ := set $listen "host" "0.0.0.0" }}
{{- $_ := set $listen "port" (int .Values.containerPorts.mcp) }}
{{- $_ := set $config "listen" $listen }}
{{- $admin := dict "enabled" true "host" "0.0.0.0" "port" (int .Values.containerPorts.admin) "insecure_bind" true }}
{{- $_ := set $config "admin" $admin }}
{{- toPrettyJson $config }}
{{- end }}
