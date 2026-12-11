#ifndef FERMENTATION_RECIPE_LOGIC_H
#define FERMENTATION_RECIPE_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "BrewProtocol.h"

#define RECIPE_MAX_STEPS 16
#define RECIPE_NAME_SIZE 49
#define RECIPE_JSON_MAX 4096
#define RECIPE_DAY_US INT64_C(86400000000)

typedef enum {
    RECIPE_CONDITION_ANY = 0, // OU
    RECIPE_CONDITION_ALL = 1, // E
} RecipeConditionMode;

typedef struct {
    char name[RECIPE_NAME_SIZE];
    float targetC;
    int64_t maximumUs;
    float gravityLimit;
    bool hasGravityLimit;
    bool useTime;
    bool useTemperature;
    uint8_t conditionMode;
} FermentationStep;

typedef struct {
    char name[RECIPE_NAME_SIZE];
    uint8_t gravityUnit;
    uint8_t confirmationSamples;
    uint8_t stepCount;
    FermentationStep steps[RECIPE_MAX_STEPS];
} FermentationRecipe;

typedef enum { RECIPE_IDLE, RECIPE_RUNNING, RECIPE_COMPLETED, RECIPE_FAULT } FermentationRecipeState;
typedef enum {
    RECIPE_REASON_NONE = 0,
    RECIPE_REASON_STARTED = 1,
    RECIPE_REASON_GRAVITY = 2,
    RECIPE_REASON_TIME = 3,
    RECIPE_REASON_CANCELLED = 4,
    RECIPE_REASON_SKIPPED = 5,
    RECIPE_REASON_TEMPERATURE = 6,
    RECIPE_REASON_COMBINED = 7,
    RECIPE_REASON_SENSOR_FAILSAFE = 8,
} FermentationRecipeReason;

typedef struct {
    bool valid;
    uint8_t unit;
    float gravity;
    int64_t receivedAtUs;
    uint32_t sensorId, bootId, sequence;
} RecipeGravitySample;

typedef struct {
    bool valid;
    float temperatureC;
    float heatingDiffC;
    float coolingDiffC;
} RecipeTemperatureSample;

typedef struct {
    FermentationRecipeState state;
    FermentationRecipeReason reason;
    uint8_t stepIndex;
    uint8_t confirmationCount;
    uint8_t tempConfirmationCount;
    int64_t elapsedUs;
    int64_t lastTickUs;
    int64_t enteredAtUs;
    bool havePreviousGravity;
    RecipeGravitySample previousGravity;
} FermentationRecipeProgress;

bool fermentation_recipe_valid(const FermentationRecipe *recipe);
bool fermentation_recipe_gravity_valid(uint8_t unit, float value);
bool fermentation_recipe_parse(const char *json, size_t length, FermentationRecipe *recipe);
struct cJSON;
struct cJSON *fermentation_recipe_json(const FermentationRecipe *recipe);
void fermentation_recipe_begin(FermentationRecipeProgress *progress, int64_t nowUs);
bool fermentation_recipe_skip(const FermentationRecipe *recipe, FermentationRecipeProgress *progress,
                              uint8_t expectedStep, int64_t nowUs);
// true quando muda de etapa ou conclui. Nunca acessa GPIO, rede, RTC ou flash.
bool fermentation_recipe_tick(const FermentationRecipe *recipe,
    FermentationRecipeProgress *progress, RecipeGravitySample sample,
    RecipeTemperatureSample tempSample, int64_t maximumSampleAgeUs, int64_t nowUs);

#endif
