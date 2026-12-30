/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "papercolor_model.h"

static PaperColorModel s_model = PaperColorModel::Unknown;

void papercolor_model_set(PaperColorModel model)
{
    s_model = model;
}

PaperColorModel papercolor_model_get()
{
    return s_model;
}

bool papercolor_is_max()
{
    return s_model == PaperColorModel::PaperColorMaxC164;
}
