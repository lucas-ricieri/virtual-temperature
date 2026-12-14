# `vtemp` — Sensor Virtual de Temperatura (Linux Kernel Module)

Módulo carregável do núcleo Linux (`LKM`) desenvolvido para a disciplina **BCC5002 – Sistemas Operacionais** (UTFPR), implementando estritamente a **Sugestão 1 (Sensor virtual de temperatura)** e os **10 requisitos obrigatórios** do enunciado.

O driver simula um sensor de temperatura que gera leituras periódicas via `delayed_work` (workqueue), mantém histórico circular no kernel, verifica limites mínimo e máximo emitindo alertas, expõe o dispositivo `/dev/vtemp` (com leitura snapshot, escrita manual e streaming bloqueante por `wait_queue`) e disponibiliza telemetria/configuração dinâmica em `/proc/vtemp/`.

**Autores:** Victor Hugo Brito Silva e Lucas Ricieri Siquinelli Pereira

---

## Estrutura do Projeto

```text
virtual-temperature/
├── Makefile                          # Kbuild (vtemp.ko) + clientes user-space
├── include/
│   ├── vtemp_uapi.h                  # Contrato público ioctl/structs (kernel <-> user)
│   └── vtemp_internal.h              # Structs internas, mutex e wrappers de compatibilidade
├── kernel/
│   ├── vtemp_main.c                  # [Dev 1] init/exit, chrdev /dev/vtemp, fops, wait_queue
│   ├── vtemp_core.c                  # [Dev 2] workqueue, geração em m°C, alertas, ioctl
│   └── vtemp_proc.c                  # [Dev 1] /proc/vtemp/{status,config,stats,history}
├── user/
│   ├── vtemp_cli.c                   # [Dev 1] Cliente C (CLI, monitor, alertas e menu)
│   └── vtemp_stress.c                # [Dev 2] Simulador concorrente com pthreads
└── scripts/
    └── demo.sh                       # [Dev 2] Validação automatizada ponta a ponta
```

---

## Pré-requisitos (Linux)

- Headers do kernel em execução e toolchain C (`gcc`, `make`):
  - **Ubuntu/Debian:** `sudo apt update && sudo apt install -y build-essential linux-headers-$(uname -r)`
  - **Fedora:** `sudo dnf install -y gcc make kernel-devel-$(uname -r)`

---

## Compilação e Carga

```bash
make clean && make
sudo insmod vtemp.ko
sudo chmod 666 /dev/vtemp
ls -l /dev/vtemp /proc/vtemp/
```

> **Nota sobre permissões:** o `chmod 666 /dev/vtemp` permite testar leituras e injeções com usuário comum, enquanto comandos administrativos (`interval`, `limits`, `reset-stats` e escrita em `/proc/vtemp/config`) exigem `CAP_SYS_ADMIN` (`sudo`), retornando `-EPERM` sem privilégio.

---

## Uso Rápido

### Monitor ao vivo (Terminal A)
```bash
# Todas as leituras em tempo real:
./user/vtemp_cli monitor

# Ou apenas alertas de limite ultrapassado:
./user/vtemp_cli alerts
```

### Operações e simulação (Terminal B)
```bash
# Leitura instantânea via /dev/vtemp:
cat /dev/vtemp
./user/vtemp_cli read
./user/vtemp_cli current
./user/vtemp_cli history 10

# Configuração via ioctl (exige sudo):
sudo ./user/vtemp_cli interval 500
sudo ./user/vtemp_cli limits 18.0 30.0

# Injeção manual via write(/dev/vtemp) gerando alertas:
./user/vtemp_cli inject 38.5          # ALERT_HIGH
./user/vtemp_cli inject 10.0          # ALERT_LOW
./user/vtemp_cli inject 24.0          # OK

# Telemetria e configuração dinâmica via /proc:
cat /proc/vtemp/status
cat /proc/vtemp/stats
cat /proc/vtemp/history
cat /proc/vtemp/config
echo "interval_ms=400 min_limit_mc=17000 max_limit_mc=31000" | sudo tee /proc/vtemp/config
```

---

## Testes de Concorrência e Demonstração Automatizada

```bash
# Bateria multi-thread com pthreads (writers, mixed e monitors):
sudo ./user/vtemp_stress all

# Roteiro completo automatizado (use --pause para apresentar passo a passo):
chmod +x scripts/demo.sh
sudo ./scripts/demo.sh
```

---

## Descarregamento Limpo

Feche eventuais monitores abertos (`Ctrl+C`) antes de remover o módulo:

```bash
sudo rmmod vtemp
dmesg | grep vtemp
```
