#include "FermentationRecipeLogic.h"

#include <math.h>
#include <string.h>

static bool nameValid(const char *name) {
    return name[0] && memchr(name, '\0', RECIPE_NAME_SIZE);
}

bool fermentation_recipe_gravity_valid(uint8_t unit, float value) {
    return isfinite(value) && (unit == BREW_UNIT_SG
        ? value >= 0.8f && value <= 1.5f
        : unit == BREW_UNIT_PLATO && value >= -10.0f && value <= 50.0f);
}

bool fermentation_recipe_valid(const FermentationRecipe *recipe) {
    if (!recipe || !nameValid(recipe->name) ||
        (recipe->gravityUnit != BREW_UNIT_SG && recipe->gravityUnit != BREW_UNIT_PLATO) ||
        !recipe->confirmationSamples || recipe->confirmationSamples > 10 ||
        !recipe->stepCount || recipe->stepCount > RECIPE_MAX_STEPS) return false;
    for (unsigned i = 0; i < recipe->stepCount; ++i) {
        const FermentationStep *step = &recipe->steps[i];
        if (!nameValid(step->name) || !isfinite(step->targetC) ||
            step->targetC < -55.0f || step->targetC > 125.0f ||
            step->maximumUs < INT64_C(1000000) || step->maximumUs > 365 * RECIPE_DAY_US ||
            (!step->useTime && !step->hasGravityLimit && !step->useTemperature) ||
            (step->conditionMode != RECIPE_CONDITION_ANY && step->conditionMode != RECIPE_CONDITION_ALL) ||
            (step->hasGravityLimit && !fermentation_recipe_gravity_valid(recipe->gravityUnit, step->gravityLimit))) return false;
    }
    return true;
}

void fermentation_recipe_begin(FermentationRecipeProgress *progress, int64_t nowUs) {
    *progress = (FermentationRecipeProgress){.state = RECIPE_RUNNING,
        .reason = RECIPE_REASON_STARTED, .lastTickUs = nowUs, .enteredAtUs = nowUs};
}

static bool advance(const FermentationRecipe *recipe, FermentationRecipeProgress *p,
                    FermentationRecipeReason reason, int64_t nowUs) {
    p->reason = reason;
    p->confirmationCount = 0;
    p->tempConfirmationCount = 0;
    if (p->stepIndex + 1 < recipe->stepCount) {
        ++p->stepIndex;
        p->elapsedUs = 0;
        p->enteredAtUs = nowUs;
    } else {
        p->state = RECIPE_COMPLETED; // Mantem o alvo da ultima etapa.
    }
    return true;
}

bool fermentation_recipe_skip(const FermentationRecipe *recipe, FermentationRecipeProgress *p,
                              uint8_t expectedStep, int64_t nowUs) {
    if (p->state != RECIPE_RUNNING || p->stepIndex != expectedStep ||
        p->stepIndex >= recipe->stepCount || nowUs < p->lastTickUs) return false;
    p->lastTickUs = nowUs;
    return advance(recipe, p, RECIPE_REASON_SKIPPED, nowUs);
}

bool fermentation_recipe_tick(const FermentationRecipe *recipe,
    FermentationRecipeProgress *p, RecipeGravitySample sample,
    RecipeTemperatureSample tempSample, int64_t maximumSampleAgeUs, int64_t nowUs) {
    if (p->state != RECIPE_RUNNING) return false;
    if (nowUs < 0 || !fermentation_recipe_valid(recipe) || p->stepIndex >= recipe->stepCount) {
        p->state = RECIPE_FAULT;
        return true;
    }
    const FermentationStep *step = &recipe->steps[p->stepIndex];
    const int64_t delta = nowUs >= p->lastTickUs ? nowUs - p->lastTickUs : 0;
    p->lastTickUs = nowUs;
    // Saturacao evita overflow; o prazo continua contando para limite da etapa/failsafe.
    if (p->elapsedUs < step->maximumUs) {
        const int64_t left = step->maximumUs - p->elapsedUs;
        p->elapsedUs += delta < left ? delta : left;
    }

    const bool gravityAlive = sample.valid && sample.receivedAtUs >= 0 &&
        sample.receivedAtUs <= nowUs && nowUs - sample.receivedAtUs <= maximumSampleAgeUs;
    const bool fresh = gravityAlive && sample.unit == recipe->gravityUnit &&
        fermentation_recipe_gravity_valid(sample.unit, sample.gravity) && sample.receivedAtUs >= p->enteredAtUs;
    const bool sameIdentity = p->havePreviousGravity &&
        sample.sensorId == p->previousGravity.sensorId && sample.bootId == p->previousGravity.bootId &&
        sample.sequence == p->previousGravity.sequence;
    const bool newSample = fresh && (!p->havePreviousGravity ||
        (!sameIdentity && sample.receivedAtUs > p->previousGravity.receivedAtUs));

    if (!fresh) p->confirmationCount = 0;
    else if (newSample) {
        // Uma lacuna longa ou troca de sensor reinicia a confirmacao.
        if (p->havePreviousGravity && (sample.sensorId != p->previousGravity.sensorId ||
            sample.receivedAtUs - p->previousGravity.receivedAtUs > maximumSampleAgeUs))
            p->confirmationCount = 0;
        p->previousGravity = sample;
        p->havePreviousGravity = true;
        if (step->hasGravityLimit && sample.gravity <= step->gravityLimit) {
            if (p->confirmationCount < recipe->confirmationSamples) ++p->confirmationCount;
        } else {
            p->confirmationCount = 0;
        }
    }

    const bool tempAlive = tempSample.valid && isfinite(tempSample.temperatureC) &&
        isfinite(tempSample.heatingDiffC) && isfinite(tempSample.coolingDiffC);
    if (step->useTemperature && tempAlive &&
        tempSample.temperatureC >= step->targetC - tempSample.heatingDiffC &&
        tempSample.temperatureC <= step->targetC + tempSample.coolingDiffC) {
        if (p->tempConfirmationCount < recipe->confirmationSamples) ++p->tempConfirmationCount;
    } else {
        p->tempConfirmationCount = 0;
    }

    // Caso todos os sensores falhem (DS18B20 e iSpindel), mantem a etapa atual
    // ate o fim do tempo limite da etapa e encerra a receita nessa etapa.
    const bool allSensorsFailed = !tempAlive && !gravityAlive;
    if (allSensorsFailed) {
        if (p->elapsedUs >= step->maximumUs) {
            p->reason = RECIPE_REASON_SENSOR_FAILSAFE;
            p->confirmationCount = 0;
            p->tempConfirmationCount = 0;
            p->state = RECIPE_COMPLETED;
            return true;
        }
        return false;
    }

    const bool timeMet = step->useTime && p->elapsedUs >= step->maximumUs;
    const bool gravityMet = step->hasGravityLimit && p->confirmationCount >= recipe->confirmationSamples;
    const bool tempMet = step->useTemperature && p->tempConfirmationCount >= recipe->confirmationSamples;

    if (step->conditionMode == RECIPE_CONDITION_ALL) {
        const bool allMet = (!step->useTime || timeMet) &&
            (!step->hasGravityLimit || gravityMet) &&
            (!step->useTemperature || tempMet);
        if (!allMet) return false;
        const unsigned enabledCount = (unsigned)step->useTime + (unsigned)step->hasGravityLimit +
            (unsigned)step->useTemperature;
        const FermentationRecipeReason reason = enabledCount > 1 ? RECIPE_REASON_COMBINED :
            step->useTime ? RECIPE_REASON_TIME :
            step->hasGravityLimit ? RECIPE_REASON_GRAVITY : RECIPE_REASON_TEMPERATURE;
        return advance(recipe, p, reason, nowUs);
    }

    // Modo OU: em empate, prioriza tempo > densidade > temperatura.
    if (timeMet) return advance(recipe, p, RECIPE_REASON_TIME, nowUs);
    if (gravityMet) return advance(recipe, p, RECIPE_REASON_GRAVITY, nowUs);
    if (tempMet) return advance(recipe, p, RECIPE_REASON_TEMPERATURE, nowUs);
    return false;
}
