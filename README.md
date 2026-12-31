# S06 IR Blaster — Daikin WRC-HPC / HPGS02 (`v2.2`)

Firmware ESPHome personalizzato per **Panamalar S06** (BK7231N / `cbu`) con:
- **Telecomando Daikin WRC-HPC / HPGS02 (`/daikin`)**: protocollo nativo completo a 64 bit (4 modalità, 4 velocità + Turbo/Quiet, temp 16–30 °C, Swing, Sleep, Timer ON/OFF, Clock) con stato salvato in flash e pagina no-scroll su mobile.
- **Feedback reale ON/OFF (`GPIO10` / `RX1`)**: lettura impulsi tachimetrici da `CN_FAN_FB` (filo bianco via diodo `1N4007`) con debounce 3 s su spegnimento, sincronizzazione automatica del display `/daikin` e protezione **anti-toggle** sul tasto Power.
- **Libreria IR generica (`/ir`)**: cattura, test RAW, export/import JSON, salvataggio su partizione FAL `userdata` (doppio banco A/B + CRC32) fino a 40 codici + pannello debug 64-bit.
- **Dashboard (`/`)**: 4 barre memorie live e storico ultimi 40 eventi S06 in stile nativo ESPHome v3.

## Setup rapido
1. Copia `secrets.example.yaml` in `secrets.yaml` e compila Wi-Fi, `ota_password` e `api_encryption_key`.
2. Compila e carica via OTA:
   ```bash
   esphome run s06_ir_blaster.yaml --device 192.168.1.200
   ```
3. In Home Assistant: **Impostazioni → Dispositivi e servizi → Aggiungi integrazione → ESPHome** → host `192.168.1.200` + `api_encryption_key` da `secrets.yaml`.

## Interfaccia Web
![Dashboard ESPHome e Memorie](interfaccia/Screenshot%202026-12-31%20150008.png)
![Telecomando Daikin WRC-HPC](interfaccia/Screenshot%202026-12-31%20150042.png)

## Hardware S06 (BK7231N / CBU)
![Panamalar S06 interno 1](panamalar%20S06/photo_2026-12-28_14-37-38.jpg)
![Panamalar S06 interno 2](panamalar%20S06/photo_2026-12-28_14-38-16.jpg)

