#!/bin/bash
# Recompila e grava o firmware MKS DLC32
# Execute como usuario marcos em um terminal

FIRMWARE_DIR="$(cd "$(dirname "$0")/Firmware" && pwd)"
BIN="$FIRMWARE_DIR/.pio/build/mks_dlc32_v2_1/firmware.bin"
SD_MOUNT="/run/media/marcos/NOVO VOLUME"
USB_PORT="/dev/ttyUSB0"

echo "=============================================="
echo "  BUILD FIRMWARE MKS DLC32"
echo "=============================================="
echo ""

cd "$FIRMWARE_DIR"

# Limpa cache corrompido antes de compilar
BUILD_DIR="$FIRMWARE_DIR/.pio/build"
if [ -d "$BUILD_DIR" ]; then
    echo "Limpando cache de build..."
    chmod -R 777 "$BUILD_DIR" 2>/dev/null
    rm -rf "$BUILD_DIR"
fi

pio run -e mks_dlc32_v2_1

echo ""
if [ $? -eq 0 ]; then
    echo "=============================================="
    echo "  BUILD OK: $BIN"
    echo "=============================================="
    ls -lh "$BIN"
    echo ""

    # --- Gravar via USB se placa conectada ---
    if [ -e "$USB_PORT" ]; then
        echo "Placa detectada em $USB_PORT"
        read -p "Gravar firmware via USB agora? [s/N] " resp
        if [[ "$resp" =~ ^[sS]$ ]]; then
            # Limpa e faz build+upload em um único comando (dois pio run separados causam FileExistsError)
            chmod -R 777 "$BUILD_DIR" 2>/dev/null; rm -rf "$BUILD_DIR"
            pio run -e mks_dlc32_v2_1 --target upload --upload-port "$USB_PORT"
        fi
    fi

    # --- Copiar para SD card se montado ---
    if [ -d "$SD_MOUNT" ]; then
        echo ""
        echo "Copiando firmware.bin para SD card..."
        cp "$BIN" "$SD_MOUNT/firmware.bin"
        sync
        echo "Copiado para: $SD_MOUNT/firmware.bin"
    fi
else
    echo ""
    echo "!!! BUILD FALHOU !!!"
fi

echo ""
echo "Pressione ENTER para fechar..."
read
