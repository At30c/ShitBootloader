# Instruções para Claude — ShitBootloader (SM)

Ler integralmente [AGENTS.md](AGENTS.md) antes de trabalhar: regras, desenho e registro.

Resumo: mini bootloader de segundo estágio do Galaxy S20+, como `/init` da ramdisk do
`boot.img`. Versão 0.1 (23/11/2026): Volume + reinicia no TWRP, Volume − no Download, nada
segue para o Android no mesmo kernel; copia os logs do boot anterior para
`/cache/shitbootloader/logs`. Compilada e conferida; não testada no aparelho. Slots A/B com
`kexec`, menu na tela e segundo sistema são planos.

Falar com o usuário só em português brasileiro. Sem Python. Tudo gerado em `out/`.
