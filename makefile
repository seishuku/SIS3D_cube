CC = wcc386
ASM = wasm
LINK = wlink

CFLAGS = -bt=dos -zq -ox -w4
AFLAGS = -zq -3r

TARGET = cube.exe
OBJS = cube.obj sis3d.obj

all : $(TARGET) .SYMBOLIC

$(TARGET) : $(OBJS)
    $(LINK) system dos32a name $@ file { $(OBJS) }

.c.obj :
    $(CC) $(CFLAGS) $[@

.asm.obj :
    $(ASM) $(AFLAGS) $[@

clean : .SYMBOLIC
    del *.obj
    del $(TARGET)

