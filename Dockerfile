FROM devkitpro/devkitarm:latest

# La imagen no admite espacios en la ruta: compilamos siempre en /work.
WORKDIR /work
COPY . .

RUN make -j"$(nproc)"
