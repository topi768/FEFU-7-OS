## Windows (PowerShell)

```powershell
cd 2
cmake -S . -B build-windows -G "MinGW Makefiles" # 1 раз при ините проекта надо
cmake --build build-windows
cd build-windows
.\process_test.exe .\child.exe
```

## Linux

```sh
cd 2
cmake -S . -B build-linux # 1 раз при ините проекта надо
cmake --build build-linux
cd build-linux
./process_test ./child
```
