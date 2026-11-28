# Adaptations FPGA & Pont UDP (`Pauline_FDC` ↔ `AlignTesterDiag`)

Ce document détaille les modifications matérielles (VHDL / Quartus) réalisées sur la branche `feat/udp-fdc-bridge` de `Pauline_FDC-main` pour permettre la capture de flux 50 MHz et l'écriture magnétique directe depuis la DDR3 via le démon ARM `pauline_udp` (en mode `--coexist`) et le client **AlignTesterDiag**.

---

## 1. Modifications VHDL dans `FPGA_Pauline/Rev_A/ip/pauline_core/`

### 1.1 `floppy_interface.vhd` — Double verrouillage d'écriture et câblage `WPT`

- **Double validation de l'écriture (`ctrl_enable_write`)** :
  ```vhdl
  ctrl_enable_write <= ctrl_control_reg(25) and ctrl_control_reg(21) and (not ctrl_control_reg(20));
  ```
  L'écriture matérielle exige simultanément `bit 25 = 1`, `bit 21 = 1` et `bit 20 (enable_dump) = 0` dans le registre `floppy_ctrl_control` (`0x8C`), évitant tout déclenchement involontaire de `WGATE` par un logiciel legacy.
- **Raccordement au contrôleur DMA et au dumper** :
  - `dmamaster` (`floppy_dma_master`) reçoit `dumper_write_mode => ctrl_enable_write`.
  - `floppy_dumper_unit` (`floppy_dumper`) reçoit dynamiquement `enable_dump => ctrl_enable_dump`, `start_write => ctrl_enable_write` et `write_protect => floppy_i_wpt` (auparavant figés à `'1'` et `'0'`).
- **Liste de sensibilité corrigée** sur le process combinatoire de sortie (`floppy_o_dir`, `floppy_o_step`, `floppy_o_write_data`, `floppy_o_write_gate`, `floppy_apple_stepper_phases`).

### 1.2 `floppy_dma_master.vhd` — Lecture DDR3 sur le canal DMA 4 en mode écriture

- Ajout du port `dumper_write_mode : in std_logic`.
- En mode dump classique (`drive_index = 4` et `dumper_write_mode = '0'`), le canal 4 injectait des zéros factices dans `pop_fifo` sans lancer de transaction Avalon-MM `avm_m1_read`.
- Lorsque `dumper_write_mode = '1'`, le canal 4 effectue de véritables lectures burst en DDR3 (`avm_m1_read <= '1'`, attente de `avm_m1_waitrequest` et `avm_m1_readdatavalid`) pour alimenter `pop_fifo` (4096 mots de 32 bits) avec le flux à écrire.
- Arrêt propre du remplissage de `pop_fifo` dès que `done_q(4) = '1'` en mode écriture (`done_q(4) = '0' or dumper_write_mode = '0'`), évitant un bouclage non désiré en fin de piste.

### 1.3 `floppy_dumper.vhd` — Sécurité matérielle `WGATE`/`WDATA` et fin d'écriture propre

- Ajout de l'entrée `write_protect : in std_logic` et du signal interne `write_done : std_logic`.
- Exposition de l'état de vidage de la FIFO de sortie : `pop_fifo_in_statusbus_b.pop_fifo_empty <= pop_fifo_empty` (lisible dans `floppy_done` bit `20`).
- **Conditions strictes d'armement (`write_enabled`)** :
  `start_write = '1' and write_protect = '0' and index_timeout_signal = '0' and write_done = '0' and stop = '0'`.
- **Séparation lecture/écriture** : `write_flag <= '1'` uniquement lorsque `enable_dump = '1' and start_write = '0'` (pas de ré-enregistrement parasites dans `read_fifo` pendant une écriture).
- **Fin de flux propre** : détection du marqueur de fin `out_status_q2(0) = '1'` -> bascule `write_done <= '1'` et `write_enabled <= '0'`, mise à zéro du shifter (`out_shifter_side0(15 downto 0) <= (others => '0')`).
- **Génération `floppy_write_gate` / `floppy_data_wr`** :
  - `WGATE` n'est activé que lorsque `write_enabled = '1'`, `pre_charged_state_q2 = '1'` et `(index_trigger_signal = '1' or ignore_index_trigger = '1')`.
  - Coupure immédiate de `WGATE` et `WDATA` sur `reset_state`, `stop`, `write_protect`, `index_timeout_signal`, `start_write = '0'` ou `write_done = '1'`.
  - Initialisation de `data_pulse_cnt` à `0xFF` (`others => '1'`) afin de ne pas émettre d'impulsion `WDATA` parasite avant le premier bit `'1'` du shifter.

### 1.4 Projet Quartus (`FPGA_Pauline/Rev_A/FPGA_Pauline_Rev_A.qsf`)

- Mise à jour de `LAST_QUARTUS_VERSION` vers `"25.1std.0 Lite Edition"` (cible Cyclone V `5CSEBA6U23I7`).
- Une fois la compilation Quartus complète effectuée (`.sof` -> conversion `.rbf`), le bitstream est déployé sur la partition boot FAT de la carte microSD de la DE10-Nano sous le nom `soc_system.rbf`.

---

## 2. Intégration avec `pauline_udp --coexist`

Le démon ARM `pauline_udp` (sources dans `Softwares_Pauline/Pauline_UDP_Standalone/` et version de référence avec `--coexist` dans le dépôt compagnon `AlignTesterDiag/Pauline_UDP_Standalone/`) exploite directement ces registres FPGA :

- **Séquence critique d'écriture DDR3** :
  1. Maintien du dumper en reset (`control_reg &= ~0x4010`).
  2. Programmation de `floppy_dump_base_address` (`0x20000000`), `floppy_dump_buffer_size` (aligné 512 o + 1024 o de padding neutre `0x00000000` pour compenser `(images_track_size - 4) - 512` dans `floppy_dma_master.vhd`).
  3. Activation de `dumper_write_mode` (`bits 21 & 25` dans `floppy_ctrl_control`, `bit 20 = 0`) **avant** de relâcher le reset DMA (`control_reg |= 0x4010`), sinon `floppy_dma_master` pré-remplit `pop_fifo` avec des zéros.
  4. Attente de fin DMA (`floppy_done` bits `4` et `20`), coupure matérielle de `WGATE` sur second front `INDEX` si `terminate_at_index`, puis `hw_stop_dumper()`.
- **Cohabitation `--coexist` avec `/usr/sbin/pauline`** :
  - `pauline_udp` démarre au boot via `/etc/rcS.d/S98_pauline_udp.sh` en veille passive (port UDP `9000`, logs dans `/var/log/pauline_udp.log`) sans ouvrir `/dev/mem`.
  - Sur réception d'un paquet valide `AlignTesterDiag` (`magic 0x504C4E01`), il arrête `/usr/sbin/pauline` et prend le contrôle du FPGA.
  - À la déconnexion (`CMD_DISCONNECT`) ou après **30 s d'inactivité UDP**, il libère `/dev/mem` et relance `/usr/sbin/pauline -home_folder:/home/pauline/Disks_Captures -server` (interface Web/WebSocket disponible sous ~10 s après rechargement de `libhxcfe.so`).
