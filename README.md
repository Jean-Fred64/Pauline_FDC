# *Pauline* **F**loppy **D**isk **C**ontroler :floppy_disk:

## Documentation Pauline  
  
:fr:  [Documentation Pauline FR](https://wernli.pages.in2p3.fr/pauline-doc/fr/)  
  
:gb:  [Documentation Pauline EN](https://wernli.pages.in2p3.fr/pauline-doc/en/)  

----  
  
### Floppy disks archiving, creation and drives simulator system.
  
- HxC2001 (https://hxc2001.com)  
- La Ludothèque Française (https://www.laludotheque.fr/)  
- NPO Game Preservation Society (https://www.gamepres.org)  
- Association MO5.COM (https://mo5.com)  

[![Pauline](https://github.com/Jean-Fred64/Pauline_FDC/blob/main/WWW/New%20interface/Medias/Pauline%20logo%20025.png)](https://sourceforge.net/p/hxcfloppyemu/code/HEAD/tree/HxCFloppyEmulator/Pauline/trunk/)

[HxC Floppy Drive Emulator Code](https://github.com/jfdelnero/Pauline)


:construction: Still WORK IN PROGRESS :construction:

[New Gui Pauline here](Softwares_Pauline/Pauline_control/DOCUMENTATION.md) # Version : GPS 🇯🇵 # Mr JeAn-FReD 🇫🇷

----

### Pont Ethernet UDP & Écriture DDR3 directe (`AlignTesterDiag`)

Les adaptations FPGA (`FPGA_Pauline/Rev_A/ip/pauline_core/`: `floppy_interface.vhd`, `floppy_dma_master.vhd`, `floppy_dumper.vhd`) permettant la capture de flux 50 MHz, l'écriture magnétique directe depuis la DDR3 (avec protection matérielle `WPT` / `WGATE`) et l'intégration avec le démon ARM `pauline_udp --coexist` sont documentées ici :

- [Adaptations FPGA & Pont UDP (`doc/FPGA_UDP_BRIDGE.md`)](doc/FPGA_UDP_BRIDGE.md)
