#pragma once
// Catálogo dos geradores VJ (o desenho está no shader PS_Gen, em gfx/Gfx.cpp — mesma ordem!)
#include <cstdint>

namespace ps {

struct GeneratorInfo {
    const char* name;     // PT (traduzido com T())
    const char* group;    // "Festa" / "Calmo"
    uint32_t colorA, colorB;
    const char* hint;
};

inline const GeneratorInfo kGenerators[] = {
    {"Túnel",            "Festa / energético", 0xFFFFDC28, 0xFFC828FF, "Anéis a vir na tua direção, mais rápidos com a batida."},
    {"Caleidoscópio",    "Festa / energético", 0xFF40C8FF, 0xFFFF40A0, "Padrão espelhado em segmentos (Complexidade = nº de segmentos)."},
    {"Strobe",           "Festa / energético", 0xFFFFFFFF, 0xFF4040FF, "Flash em cada batida (Tamanho = duração do flash)."},
    {"Barras",           "Festa / energético", 0xFF20E0FF, 0xFFFF3080, "Barras que se acendem em sequência com a batida."},
    {"Plasma",           "Festa / energético", 0xFFFF6020, 0xFF20A0FF, "Ondas de cor líquidas."},
    {"Estrelas",         "Festa / energético", 0xFFFFFFFF, 0xFFFFC060, "Campo de estrelas a voar (Complexidade = quantidade)."},
    {"Grelha retro",     "Festa / energético", 0xFFFF40E0, 0xFF30A0FF, "Chão em grelha néon com sol, estilo anos 80."},
    {"Ondas da batida",  "Festa / energético", 0xFFFFDC28, 0xFF7030FF, "Círculos que nascem no centro em cada batida."},
    {"Laser",            "Festa / energético", 0xFF30FF30, 0xFF3030FF, "Leque de raios laser a varrer (Complexidade = nº de raios)."},
    {"Xadrez",           "Festa / energético", 0xFFFFFFFF, 0xFF000000, "Quadrados que trocam a cada batida."},
    {"Espiral",          "Festa / energético", 0xFFFF8020, 0xFF8020FF, "Espiral hipnótica a rodar."},
    {"Raios de luz",     "Calmo / igreja / ambiente", 0xFF80E0FF, 0xFF402010, "Feixes de luz suaves de cima (igreja, palco)."},
    {"Gradiente suave",  "Calmo / igreja / ambiente", 0xFFFF9040, 0xFF8030C0, "Duas cores a fluir devagar (fundo para louvor/oradores)."},
    {"Bokeh",            "Calmo / igreja / ambiente", 0xFF80D0FF, 0xFFFFB060, "Círculos desfocados a flutuar."},
    {"Nuvens",           "Calmo / igreja / ambiente", 0xFFFFE0C0, 0xFF603010, "Fumo/nuvens a mover devagar."},
    {"Partículas",       "Calmo / igreja / ambiente", 0xFFFFFFFF, 0xFFFFC080, "Pó de luz a subir suavemente."},
    {"Cor lisa",         "Calmo / igreja / ambiente", 0xFF202020, 0xFF000000, "Uma só cor (pulsa com a batida se quiseres)."},
    {"Contorno das slices", "Slices (Saída avançada)", 0xFFFFC020, 0xFFFF40FF, "Contornos néon à volta de cada slice da Saída avançada, com luzes a correr, radar, sequência ou strobe (como o SliceTracer)."},
    {"Ondas op-art",     "Mapping (caixas e paredes)", 0xFF000000, 0xFFE8FFD0, "Riscas onduladas em movimento (zebra), ficam muito bem em caixas e cubos."},
    {"Grelha néon",      "Mapping (caixas e paredes)", 0xFFFFC040, 0xFFFFFFFF, "Grelha de linhas com varrimento na batida (o look clássico de mapping; também ajuda a alinhar)."},
    {"Riscas diagonais", "Mapping (caixas e paredes)", 0xFFFFFFFF, 0xFF3030E0, "Riscas a deslizar (tipo bengala de Natal ou fita de obras)."},
    {"Mosaico vitral",   "Mapping (caixas e paredes)", 0xFFFF6030, 0xFF8040FF, "Mosaico caleidoscópico em azulejos (Complexidade = segmentos)."},
    {"Manchas de luz",   "Mapping (caixas e paredes)", 0xFF301810, 0xFFFFF0C0, "Manchas de luz a deslizar sobre pontos de LED."},
    {"Hexágonos",        "Mapping (caixas e paredes)", 0xFF402010, 0xFFFFD040, "Favo de hexágonos que se acendem com a batida."},
    {"Labirinto",        "Mapping (caixas e paredes)", 0xFFFF40C0, 0xFF40FFFF, "Linhas curvas em labirinto com cor a fluir (Complexidade > metade = muda na batida)."},
    {"Pontos meio-tom",  "Mapping (caixas e paredes)", 0xFFFFFFFF, 0xFFFF8020, "Pontos que crescem e encolhem em onda."},
};
inline constexpr int kGenSliceTracer = 17;   // os padrões de mapping vêm a seguir (18..25)
inline constexpr int kGeneratorCount = (int)(sizeof(kGenerators) / sizeof(kGenerators[0]));

} // namespace ps
