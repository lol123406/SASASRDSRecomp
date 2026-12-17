# Sonic & Sega All-Stars Racing Nintendo DS to Android Static Recompilation Project

- This Project targets Android Devices Such as the Nvidia Shield (2012), Ayn Thor and Ayn Odin 3 (android 4.4.2, android 13 and 15)
- Prioritize optimization and efficiency. The project goal is to achieve a native 1280x720 60fps on the shield,  1920x1080 120fps on the Ayn Thor and 1080p 120fps on the AYN Odin 3 with as few graphical errors possible.
- The game's files are available in .\Game\
- All necessary tools and toolkits are kept in .\toolchains\
- Run Python tools from the repository root with `.\.venv\Scripts\python.exe`. This project venv includes Pillow (`from PIL import Image`) and can be used without activation.
- This project will primarily be developed through AI agents, but will be thoroughly tested on real devices.
- This project will be entirely for personal use, there will be no distribution of files.
- Keep a log for future AI Agents in order to reduce having to re-read the entire project in the future. Also note what the project is ready next for. available as .\AGENT_LOG.md (see Logging system below). 
- regularly perform cleanup on the log so that it doesn't bloat and leave outdated information, .\AGENT_LOG_ADDENDUM.md is available for anything removed from the main log
- Avoid simply adapting a single game emulator wrapper for this game. Properly adapt the game's code to the target hardware. Target native Android API implementation.
- Preserve compatibility for other hardware running Mali & Adreno graphics
- Keep extra feature implementation and mod support a possibility.
- Keep the work on the game open and adaptable in case of future ports to different platforms.
- Avoid cheap performance workaround cheats, diagnose the true source of the problem and try to fix the problem at the source
- There are notes from user observations running the game independently as well as a future noted port wishlist available in ./observations.txt
- prepare for any sudden interruptions, put measures in place to be able to resume work in case of a power outage or sudden cut outs, write down currently partially implemented work
- natively adapt everything to be as single-screen accessible and 16:9 as possible
- "thor" = device product:kalama, "shield" = device product:thor
