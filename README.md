# inhibit-standby

Verhindert den System-Standby unter Linux, wenn die CPU- oder GPU-VRAM-Auslastung ein konfigurierbares Limit übersteigt. Die GPU-Überwachung erfolgt per Vulkan (`VK_EXT_memory_budget`). Bei mehreren GPUs wird jene mit der höchsten Auslastung herangezogen.

## Abhängigkeiten

- GCC oder ein C11-kompatibler Compiler
- Vulkan-SDK (`vulkan-headers`, `vulkan-icd-loader`)
- systemd (`libsystemd`)

### Arch Linux

```bash
sudo pacman -S vulkan-headers vulkan-icd-loader systemd
```

### Debian / Ubuntu

```bash
sudo apt install libvulkan-dev libsystemd-dev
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
  -t, --threshold PROZENT   CPU/GPU-Schwelle in Prozent (Standard: 10)
  -p, --poll SEKUNDEN       Intervall zwischen den Messungen (Standard: 2)
  -h, --help                Hilfe anzeigen
```

### Beispiele

```bash
# Standby bei 20 % Auslastung verhindern, alle 5 Sekunden prüfen
inhibit-standby -t 20.0 -p 5

# Defaults (10 %, 2 s)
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
ExecStart=/usr/local/bin/inhibit-standby -t 20.0 -p 5
```

## Funktionsweise

| Komponente | Methode |
|------------|---------|
| CPU | `/proc/stat` — Differenzmessung über zwei Polls |
| GPU VRAM | Vulkan `VK_EXT_memory_budget` — Abfrage pro physischem Gerät |
| Standby-Sperre | D-Bus an `org.freedesktop.login1.Manager.Inhibit` |

Solange die CPU- **oder** GPU-Auslastung über dem Schwellwert liegt, wird ein systemd-Inhibitor gehalten, der den System-Sleep blockiert. Fällt die Auslastung unter den Schwellwert, wird der Inhibitor freigegeben.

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
