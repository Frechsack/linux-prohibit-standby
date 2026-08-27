# inhibit-standby

Verhindert den System-Standby unter Linux, wenn die CPU- oder GPU-VRAM-Auslastung ein konfigurierbares Limit übersteigt. GPU-Überwachung via sysfs (`/sys/class/drm/card*/device/mem_info_vram_*`).

## Abhängigkeiten

- GCC oder ein C11-kompatibler Compiler
- systemd (`libsystemd`)

### Arch Linux

```bash
sudo pacman -S systemd
```

### Debian / Ubuntu

```bash
sudo apt install libsystemd-dev
```

## Kompilierung

```bash
make
```

## Installation

```bash
sudo make install
```

Dies installiert die Binary nach `/usr/local/bin/inhibit-standby` und die systemd-Unit nach `/usr/lib/systemd/system/`.

## Nutzung

```
inhibit-standby [Optionen]

Optionen:
  -tc, --threshold-cpu PROZENT   CPU-Schwelle (Standard: 10)
  -tg, --threshold-gpu PROZENT   GPU-VRAM-Schwelle (Standard: 10)
  -t,  --threshold PROZENT       Kurzform: setzt beide Schwellen
  -p,  --poll SEKUNDEN           Intervall zwischen den Messungen (Standard: 2)
  -h,  --help                    Hilfe anzeigen
```

### Beispiele

```bash
# CPU-Schwelle 20 %, GPU-Schwelle 80 %, alle 5 Sekunden prüfen
inhibit-standby -tc 20.0 -tg 80.0 -p 5

# Beide Schwellen auf 30 %
inhibit-standby -t 30.0

# Defaults (CPU 10 %, GPU 10 %, 2 s)
inhibit-standby
```

## systemd-Service

```bash
sudo systemctl enable --now inhibit-standby
```

Parameter in der Unit übergeben:

```bash
sudo systemctl edit inhibit-standby
```

```ini
[Service]
ExecStart=
ExecStart=/usr/local/bin/inhibit-standby -tc 20.0 -tg 80.0 -p 5
```

## Funktionsweise

| Komponente | Methode |
|------------|---------|
| CPU | `/proc/stat` — Differenzmessung über zwei Polls |
| GPU VRAM | sysfs (`/sys/class/drm/card*/device/mem_info_vram_*`) |
| Standby-Sperre | D-Bus an `org.freedesktop.login1.Manager.Inhibit` |

Solange die CPU- oder GPU-Auslastung über ihrem jeweiligen Schwellwert liegt, wird ein systemd-Inhibitor gehalten, der den System-Sleep blockiert. Fällt die Auslastung unter den Schwellwert, wird der Inhibitor freigegeben.

## Projektstruktur

```
linux-prohibit-standby/
├── src/main.c                  # Quellcode
├── Makefile
├── inhibit-standby.service     # systemd-Unit
└── README.md
```

## Lizenz

Keine Lizenz angegeben. Verwendung auf eigene Gefahr.
