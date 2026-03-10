#include "Door.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include "pico/stdlib.h"

Door::Door(StepperMotor& motor,
           Encoder& encoder,
           LimitSwitch& topLimit,
           LimitSwitch& bottomLimit,
           GarageMQTT& mqtt,
           StatusLeds& leds)
    : motor_(motor),
      encoder_(encoder),
      topLimit_(topLimit),
      bottomLimit_(bottomLimit),
      mqtt_(mqtt),
      leds_(leds),
      doorState_(DoorState::CLOSED),
      errorState_(ErrorState::NORMAL),
      calibrationState_(CalibrationState::NOT_CALIBRATED),
      direction_(Direction::NONE),
      lastMotionDirection_(Direction::NONE),
      currentPosition_(0),
      totalTravelSteps_(0),
      encoderDeltaAccumulator_(0),
      commandedStepsSinceEncoderMove_(0),
      calibrationMeasuredEncoderSteps_(0),
      calibrationPhase_(CalibrationPhase::IDLE),
      statusDirty_(true),
      lastStepMs_(0)
{
}

void Door::init()
{
    PersistentData data{};

    if (Eeprom::load(data) && data.calibrated == 1 && data.maxPosition > 0)
    {
        calibrationState_ = CalibrationState::CALIBRATED;
        totalTravelSteps_ = data.maxPosition;
        currentPosition_ = data.currentPosition;

        if (currentPosition_ < 0)
        {
            currentPosition_ = 0;
        }
        if (currentPosition_ > totalTravelSteps_)
        {
            currentPosition_ = totalTravelSteps_;
        }

        if (currentPosition_ == 0)
        {
            doorState_ = DoorState::CLOSED;
        }
        else if (currentPosition_ == totalTravelSteps_)
        {
            doorState_ = DoorState::OPEN;
        }
        else
        {
            doorState_ = DoorState::STOPPED;
        }

        direction_ = Direction::NONE;

        if (data.lastDirection <= static_cast<uint8_t>(Direction::NONE))
        {
            lastMotionDirection_ = static_cast<Direction>(data.lastDirection);
        }
        else
        {
            lastMotionDirection_ = Direction::NONE;
        }
    }
    else
    {
        calibrationState_ = CalibrationState::NOT_CALIBRATED;
        doorState_ = DoorState::CLOSED;
        errorState_ = ErrorState::NORMAL;
        direction_ = Direction::NONE;
        lastMotionDirection_ = Direction::NONE;
        currentPosition_ = 0;
        totalTravelSteps_ = 0;
    }

    errorState_ = ErrorState::NORMAL;
    calibrationPhase_ = CalibrationPhase::IDLE;
    encoderDeltaAccumulator_ = 0;
    commandedStepsSinceEncoderMove_ = 0;
    calibrationMeasuredEncoderSteps_ = 0;
    statusDirty_ = true;
}

void Door::update()
{
    const int delta = Encoder::consumeDelta();
    encoderDeltaAccumulator_ += delta;

    handleCalibration();

    if (calibrationState_ != CalibrationState::CALIBRATING)
    {
        updatePositionFromEncoder(delta);
        updateMovement();
        detectStuck();
    }

    updateLeds();
    publishStatusIfNeeded();
}

void Door::onSw1Pressed()
{
    if (calibrationState_ == CalibrationState::CALIBRATING)
    {
        return;
    }

    if (calibrationState_ != CalibrationState::CALIBRATED)
    {
        std::cout << "Door is not calibrated. Press SW0 + SW2 to calibrate first." << std::endl;
        return;
    }

    switch (doorState_)
    {
        case DoorState::CLOSED:
            startOpening();
            break;

        case DoorState::OPEN:
            startClosing();
            break;

        case DoorState::OPENING:
        case DoorState::CLOSING:
            stopDoor(true);
            break;

        case DoorState::STOPPED:
            if (lastMotionDirection_ == Direction::UP)
            {
                startClosing();
            }
            else if (lastMotionDirection_ == Direction::DOWN)
            {
                startOpening();
            }
            else
            {
                startOpening();
            }
            break;
        default: ;
    }
}

void Door::onCalibrationRequested()
{
    if (calibrationState_ == CalibrationState::CALIBRATING)
    {
        return;
    }

    motor_.stop();

    errorState_ = ErrorState::NORMAL;
    calibrationState_ = CalibrationState::CALIBRATING;
    calibrationPhase_ = CalibrationPhase::GO_BOTTOM;

    direction_ = Direction::DOWN;
    lastMotionDirection_ = Direction::NONE;
    doorState_ = DoorState::STOPPED;

    currentPosition_ = 0;
    totalTravelSteps_ = 0;
    encoderDeltaAccumulator_ = 0;
    commandedStepsSinceEncoderMove_ = 0;
    calibrationMeasuredEncoderSteps_ = 0;
    lastStepMs_ = 0;

    statusDirty_ = true;

    std::cout << "Calibration requested" << std::endl;
}

void Door::onRemoteCommand(const char* command)
{
    if (command == nullptr)
    {
        mqtt_.publishResponse("ERROR: null command");
        return;
    }

    char cmd[64];
    std::strncpy(cmd, command, sizeof(cmd) - 1);
    cmd[sizeof(cmd) - 1] = '\0';

    size_t len = std::strlen(cmd);
    while (len > 0 && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r' || cmd[len - 1] == ' '))
    {
        cmd[len - 1] = '\0';
        --len;
    }

    std::cout << "Remote command parsed: [" << cmd << "]" << std::endl;

    if (std::strcmp(cmd, "STATUS") == 0)
    {
        statusDirty_ = true;
        publishStatusIfNeeded();
        mqtt_.publishResponse("OK: status published");
        return;
    }
    if (calibrationState_ == CalibrationState::CALIBRATING)
    {
        mqtt_.publishResponse("ERROR: calibration in progress");
        return;
    }

    if (std::strcmp(cmd, "CALIBRATE") == 0)
    {
        onCalibrationRequested();
        mqtt_.publishResponse("OK: calibration started");
        return;
    }

    if (calibrationState_ != CalibrationState::CALIBRATED)
    {
        mqtt_.publishResponse("ERROR: not calibrated");
        return;
    }

    if (std::strcmp(cmd, "OPEN") == 0)
    {
        if (doorState_ == DoorState::OPEN)
        {
            mqtt_.publishResponse("OK: already open");
            return;
        }

        startOpening();
        mqtt_.publishResponse("OK: opening");
        return;
    }

    if (std::strcmp(cmd, "CLOSE") == 0)
    {
        if (doorState_ == DoorState::CLOSED)
        {
            mqtt_.publishResponse("OK: already closed");
            return;
        }

        startClosing();
        mqtt_.publishResponse("OK: closing");
        return;
    }

    if (std::strcmp(cmd, "STOP") == 0)
    {
        if (doorState_ != DoorState::OPENING && doorState_ != DoorState::CLOSING)
        {
            mqtt_.publishResponse("OK: already stopped");
            return;
        }

        stopDoor(true);
        mqtt_.publishResponse("OK: stopped");
        return;
    }

    if (std::strcmp(cmd, "TOGGLE") == 0)
    {
        onSw1Pressed();
        mqtt_.publishResponse("OK: toggle executed");
        return;
    }

    mqtt_.publishResponse("ERROR: unknown command");
}

DoorState Door::getDoorState() const
{
    return doorState_;
}

ErrorState Door::getErrorState() const
{
    return errorState_;
}

CalibrationState Door::getCalibrationState() const
{
    return calibrationState_;
}

Direction Door::getDirection() const
{
    return direction_;
}

void Door::startOpening()
{
    if (calibrationState_ != CalibrationState::CALIBRATED)
    {
        return;
    }

    errorState_ = ErrorState::NORMAL;
    direction_ = Direction::UP;
    lastMotionDirection_ = Direction::UP;
    doorState_ = DoorState::OPENING;
    commandedStepsSinceEncoderMove_ = 0;
    encoderDeltaAccumulator_ = 0;
    statusDirty_ = true;
}

void Door::startClosing()
{
    if (calibrationState_ != CalibrationState::CALIBRATED)
    {
        return;
    }

    errorState_ = ErrorState::NORMAL;
    direction_ = Direction::DOWN;
    lastMotionDirection_ = Direction::DOWN;
    doorState_ = DoorState::CLOSING;
    commandedStepsSinceEncoderMove_ = 0;
    encoderDeltaAccumulator_ = 0;
    statusDirty_ = true;
}

void Door::stopDoor(bool userInitiated)
{
    motor_.stop();
    direction_ = Direction::NONE;

    if (currentPosition_ <= 0)
    {
        currentPosition_ = 0;
        doorState_ = DoorState::CLOSED;
    }
    else if (totalTravelSteps_ > 0 && currentPosition_ >= totalTravelSteps_)
    {
        currentPosition_ = totalTravelSteps_;
        doorState_ = DoorState::OPEN;
    }
    else
    {
        doorState_ = DoorState::STOPPED;
        if (!userInitiated)
        {
            // giữ lastMotionDirection_ để lần bấm SW1 sau có thể đảo hướng đúng
        }
    }

    statusDirty_ = true;
    savePersistentState();
}

void Door::updatePositionFromEncoder(int delta)
{
    if (calibrationState_ != CalibrationState::CALIBRATED)
    {
        return;
    }

    if (doorState_ != DoorState::OPENING && doorState_ != DoorState::CLOSING)
    {
        return;
    }

    if (delta == 0)
    {
        return;
    }

    currentPosition_ += delta;

    if (currentPosition_ < 0)
    {
        currentPosition_ = 0;
    }

    if (totalTravelSteps_ > 0 && currentPosition_ > totalTravelSteps_)
    {
        currentPosition_ = totalTravelSteps_;
    }
}

void Door::updateMovement()
{
    if (doorState_ != DoorState::OPENING && doorState_ != DoorState::CLOSING)
    {
        return;
    }

    const uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - lastStepMs_ < STEP_INTERVAL_MS)
    {
        return;
    }
    lastStepMs_ = now;

    if (direction_ == Direction::UP)
    {
        if (topLimit_.isPressed())
        {
            motor_.stop();
            direction_ = Direction::NONE;
            currentPosition_ = totalTravelSteps_;
            doorState_ = DoorState::OPEN;
            statusDirty_ = true;
            savePersistentState();
            std::cout << "Door reached TOP and is now OPEN." << std::endl;
            return;
        }

        stepTowardTop();
        commandedStepsSinceEncoderMove_++;
    }
    else if (direction_ == Direction::DOWN)
    {
        if (bottomLimit_.isPressed())
        {
            motor_.stop();
            direction_ = Direction::NONE;
            currentPosition_ = 0;
            doorState_ = DoorState::CLOSED;
            statusDirty_ = true;
            savePersistentState();
            std::cout << "Door reached BOTTOM and is now CLOSED." << std::endl;
            return;
        }

        stepTowardBottom();
        commandedStepsSinceEncoderMove_++;
    }
}

void Door::detectStuck()
{
    if (doorState_ != DoorState::OPENING && doorState_ != DoorState::CLOSING)
    {
        return;
    }

    if (encoderDeltaAccumulator_ != 0)
    {
        encoderDeltaAccumulator_ = 0;
        commandedStepsSinceEncoderMove_ = 0;
        return;
    }

    if (commandedStepsSinceEncoderMove_ > STUCK_STEP_THRESHOLD)
    {
        enterStuckError();
        std::cout << "Door stuck detected. Calibration lost." << std::endl;
        std::cout << "Check the door and press SW0 + SW2 to calibrate again." << std::endl;
    }
}

void Door::handleCalibration()
{
    if (calibrationState_ != CalibrationState::CALIBRATING)
    {
        return;
    }

    const uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - lastStepMs_ < STEP_INTERVAL_MS)
    {
        return;
    }
    lastStepMs_ = now;

    if (encoderDeltaAccumulator_ != 0)
    {
        calibrationMeasuredEncoderSteps_ += std::abs(encoderDeltaAccumulator_);
        encoderDeltaAccumulator_ = 0;
        commandedStepsSinceEncoderMove_ = 0;
    }

    switch (calibrationPhase_)
    {
        case CalibrationPhase::GO_BOTTOM:
        {
            if (bottomLimit_.isPressed())
            {
                motor_.stop();
                currentPosition_ = 0;
                calibrationMeasuredEncoderSteps_ = 0;
                commandedStepsSinceEncoderMove_ = 0;
                calibrationPhase_ = CalibrationPhase::GO_TOP;
                direction_ = Direction::UP;
                std::cout << "Bottom found. Moving to top..." << std::endl;
                statusDirty_ = true;
                return;
            }

            stepTowardBottom();
            commandedStepsSinceEncoderMove_++;
            break;
        }

        case CalibrationPhase::GO_TOP:
        {
            if (topLimit_.isPressed())
            {
                motor_.stop();
                totalTravelSteps_ = calibrationMeasuredEncoderSteps_;
                currentPosition_ = totalTravelSteps_;
                direction_ = Direction::NONE;
                lastMotionDirection_ = Direction::UP;
                doorState_ = DoorState::OPEN;
                errorState_ = ErrorState::NORMAL;
                calibrationState_ = CalibrationState::CALIBRATED;
                calibrationPhase_ = CalibrationPhase::IDLE;
                statusDirty_ = true;
                savePersistentState();

                std::cout << "Calibration finished. Travel steps: " << totalTravelSteps_ << std::endl;
                return;
            }

            stepTowardTop();
            commandedStepsSinceEncoderMove_++;
            break;
        }

        case CalibrationPhase::IDLE:
            return;
    }

    if (commandedStepsSinceEncoderMove_ > CALIBRATION_STUCK_THRESHOLD)
    {
        enterStuckError();
        calibrationPhase_ = CalibrationPhase::IDLE;
        std::cout << "Calibration failed: door stuck detected." << std::endl;
        std::cout << "Check the door and press SW0 + SW2 to try calibration again." << std::endl;
    }
}

void Door::stepTowardTop()
{
    motor_.stepBackward();
}

void Door::stepTowardBottom()
{
    motor_.stepForward();
}

void Door::updateLeds()
{
    leds_.update(doorState_, calibrationState_, errorState_);
}

void Door::publishStatusIfNeeded()
{
    if (!statusDirty_)
    {
        return;
    }

    char payload[128];
    std::snprintf(payload,
                  sizeof(payload),
                  "{\"door\":\"%s\",\"error\":\"%s\",\"calibration\":\"%s\"}",
                  toStringDoorStateReport(doorState_),
                  toStringErrorState(errorState_),
                  toStringCalibrationState(calibrationState_));

    mqtt_.publishStatus(payload);
    statusDirty_ = false;
}

void Door::savePersistentState()
{
    PersistentData data{};
    data.calibrated = (calibrationState_ == CalibrationState::CALIBRATED) ? 1 : 0;
    data.doorState = static_cast<uint8_t>(doorState_);
    data.lastDirection = static_cast<uint8_t>(lastMotionDirection_);
    data.maxPosition = totalTravelSteps_;
    data.currentPosition = currentPosition_;
    Eeprom::save(data);
}

void Door::enterStuckError()
{
    motor_.stop();
    direction_ = Direction::NONE;
    errorState_ = ErrorState::DOOR_STUCK;
    calibrationState_ = CalibrationState::NOT_CALIBRATED;
    calibrationPhase_ = CalibrationPhase::IDLE;
    totalTravelSteps_ = 0;
    doorState_ = (currentPosition_ <= 0) ? DoorState::CLOSED : DoorState::STOPPED;
    statusDirty_ = true;
    savePersistentState();
}