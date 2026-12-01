#pragma once
// Texto → imagem RGBA (alfa direto), com DirectWrite. Usado pelos clips de texto.
#include "core/Model.h"
#include <string>
#include <vector>

namespace ps {

// desenha o texto numa imagem w×h transparente; devolve false se falhar
bool renderTextRGBA(const TextParams& t, int w, int h, std::vector<uint8_t>& rgba);
// nomes das letras instaladas no Windows (ordenados; guardados depois da 1.ª chamada)
const std::vector<std::string>& systemFonts();

} // namespace ps
