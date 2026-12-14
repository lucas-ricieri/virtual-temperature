#!/usr/bin/env bash
#
# Funcionalidade: demonstração completa do driver vtemp, dividida em 7
#                 cenas. Compila e carrega o módulo, usa todas as
#                 interfaces, roda o teste de concorrência e descarrega o
#                 módulo. Para na primeira falha.
# Autor(es):      Victor Hugo Brito Silva
#                 Lucas Ricieri Siquinelli Pereira
# Data:           14/12/2026
#
# Executar: sudo ./scripts/demo.sh [--pause]
#           Com --pause espera ENTER entre as cenas.
#
set -euo pipefail

PAUSE=0
if [[ "${1:-}" == "--pause" ]]; then
	PAUSE=1
fi

if [[ "${EUID}" -ne 0 ]]; then
	echo "Execute este script com sudo: sudo $0 [--pause]" >&2
	exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${ROOT_DIR}"

CLI="./user/vtemp_cli"
STRESS="./user/vtemp_stress"
LOADED_BY_SCRIPT=0

# Espera ENTER quando o script roda com --pause. Sem parâmetros.
pause_step() {
	if [[ "${PAUSE}" -eq 1 ]]; then
		echo ""
		read -r -p "[ENTER para continuar] " _
	fi
}

# Mostra o título de uma cena entre duas linhas. $1 é o título.
banner() {
	echo ""
	echo "============================================================"
	echo " $1"
	echo "============================================================"
}

# Roda na saída, mesmo depois de uma falha, e descarrega o módulo se
# este script o carregou. Sem parâmetros.
cleanup() {
	if [[ "${LOADED_BY_SCRIPT}" -eq 1 ]] && lsmod | grep -q '^vtemp\b'; then
		rmmod vtemp || true
	fi
}
trap cleanup EXIT

banner "Cena 1: Compilacao limpa e carga do modulo"
make clean && make
if lsmod | grep -q '^vtemp\b'; then
	rmmod vtemp
fi
insmod vtemp.ko
LOADED_BY_SCRIPT=1
chmod 666 /dev/vtemp
ls -l /dev/vtemp /proc/vtemp/
pause_step

banner "Cena 2: Controle de privilegio (EPERM) e configuracao via ioctl"
if [[ -n "${SUDO_USER:-}" && "${SUDO_USER}" != "root" ]]; then
	echo "Testando ioctl SET_INTERVAL sem privilegio como '${SUDO_USER}' (deve falhar com EPERM)..."
	if su -s /bin/bash "${SUDO_USER}" -c "'${ROOT_DIR}/user/vtemp_cli' interval 500"; then
		echo "ERRO: operacao sem root deveria ter falhado!" >&2
		exit 1
	fi
else
	echo "(Rodando diretamente como root; pulando subteste de usuario nao-privilegiado)"
fi
${CLI} interval 500
${CLI} limits 18.0 30.0
pause_step

banner "Cena 3: Coleta periodica automatica, read(), ioctl e /proc/status"
sleep 2
cat /dev/vtemp
${CLI} read
${CLI} current
${CLI} history 10
cat /proc/vtemp/status
pause_step

banner "Cena 4: Injecao manual via write() e geracao de alertas"
${CLI} inject 38.5
${CLI} inject 10.0
${CLI} inject 24.0
${CLI} history 5
dmesg | grep 'vtemp: ALERTA' | tail -n 5 || true
pause_step

banner "Cena 5: Validacao de erros e configuracao atomica em /proc/vtemp/config"
echo "Testando interval 50 (abaixo do minimo -> EINVAL)..."
if ${CLI} interval 50; then
	echo "ERRO: interval 50 deveria ter falhado!" >&2
	exit 1
fi
echo "Testando limits 40.0 20.0 (min >= max -> EINVAL)..."
if ${CLI} limits 40.0 20.0; then
	echo "ERRO: limits invertidos deveriam ter falhado!" >&2
	exit 1
fi
echo "Testando escrita invalida 'abc' em /dev/vtemp..."
if printf 'abc\n' > /dev/vtemp; then
	echo "ERRO: 'abc' deveria ter falhado!" >&2
	exit 1
fi
echo "Testando escrita fora da faixa '999.0' em /dev/vtemp..."
if printf '999.0\n' > /dev/vtemp; then
	echo "ERRO: '999.0' deveria ter falhado!" >&2
	exit 1
fi
echo "Testando min_limit_mc=50000 em /proc/vtemp/config (min >= max -> EINVAL)..."
if printf 'min_limit_mc=50000\n' > /proc/vtemp/config; then
	echo "ERRO: min_limit_mc=50000 deveria ter falhado!" >&2
	exit 1
fi
echo "Aplicando configuracao valida em /proc/vtemp/config..."
printf 'interval_ms=400 min_limit_mc=17000 max_limit_mc=31000 step_mc=1200\n' > /proc/vtemp/config
cat /proc/vtemp/config
pause_step

banner "Cena 6: Testes de concorrencia (vtemp_stress) e estatisticas"
${STRESS} all
echo ""
cat /proc/vtemp/stats
echo ""
cat /proc/vtemp/history | tail -n 10
pause_step

banner "Cena 7: Descarregamento limpo (rmmod) e verificacao do dmesg"
rmmod vtemp
LOADED_BY_SCRIPT=0
if [[ -e /dev/vtemp || -e /proc/vtemp ]]; then
	echo "ERRO: recursos residuais encontrados apos rmmod!" >&2
	exit 1
fi
dmesg | grep 'vtemp:' | tail -n 15
echo ""
echo "Demo concluida com sucesso!"
