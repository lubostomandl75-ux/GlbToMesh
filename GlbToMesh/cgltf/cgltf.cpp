/**
 * @file      cgltf.cpp
 * @author    Lubomír Tomandl (info@web-data.cz)
 * @brief     Implementace knihovny cgltf (jediný překladový celek s CGLTF_IMPLEMENTATION)
 * @version   1.0
 *
 * @copyright (c) Lubomír Tomandl - Angry Developer Studio
 *
 * Knihovna cgltf (https://github.com/jkuhlmann/cgltf, licence MIT, viz LICENSE) se používá beze změny. Výchozí čtení souborů
 * přes fopen se nepoužívá (GltfLoader má vlastní kvůli cestám Unicode a kontrole odkazů mimo adresář dokumentu).
 */

#define _CRT_SECURE_NO_WARNINGS
#define CGLTF_IMPLEMENTATION

#include "cgltf.h"
