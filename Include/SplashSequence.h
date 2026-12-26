#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Splash
{
    class SplashSequence
    {
    public:
        enum class ImageState
        {
            Pending,
            Available,
            Unavailable,
            Ready
        };

        struct Image
        {
            std::string path;
            std::size_t slot = 0;
            ImageState state = ImageState::Pending;
            int uploadAttempts = 0;
        };

        static constexpr int MaxUploadAttempts = 3;

        // Adds one image in playback order and returns its stable slot, without performing I/O or owning image resources.
        std::size_t AddImage(std::string path)
        {
            const std::size_t slot = images_.size();
            images_.push_back({ std::move(path), slot });
            return slot;
        }

        // Resets presentation-only state and per-image retry/readiness state before a new display, retaining stable paths and slots.
        void ResetPresentation()
        {
            currentSlot_.reset();
            frozen_ = false;
            hasPreparedFrame_ = false;
            lastPreparedFrame_ = 0;
            for (Image& image : images_)
            {
                image.state = ImageState::Pending;
                image.uploadAttempts = 0;
            }
        }

        // Marks a decoded image eligible for ordered selection; it does not retain decoded pixels or GPU resources.
        void MarkAvailable(std::size_t slot)
        {
            if (Image* image = Find(slot))
                image->state = ImageState::Available;
        }

        // Permanently skips an image for this presentation and selects the next available image unless selection is frozen.
        void MarkUnavailable(std::size_t slot)
        {
            if (Image* image = Find(slot))
                image->state = ImageState::Unavailable;
            if (currentSlot_ == slot && !frozen_)
                SelectNextAvailable();
        }

        // Reserves one of the maximum three upload attempts for a slot and rejects attempts after fade freeze, readiness, or the retry limit.
        bool BeginUploadAttempt(std::size_t slot)
        {
            Image* image = Find(slot);
            if (frozen_ || !image || image->state == ImageState::Unavailable || image->state == ImageState::Ready ||
                image->uploadAttempts >= MaxUploadAttempts)
                return false;
            ++image->uploadAttempts;
            return true;
        }

        // Marks an image GPU-ready after its caller-owned upload succeeds, without taking ownership of the uploaded texture.
        void MarkReady(std::size_t slot)
        {
            if (Image* image = Find(slot))
                image->state = ImageState::Ready;
        }

        // Marks the selected image ready to display and prevents this selection from changing during final fade-out.
        void FreezeSelection()
        {
            frozen_ = true;
        }

        // Selects the next available slot in insertion order, preserving the current selection when no later slot exists.
        bool SelectNextAvailable()
        {
            if (frozen_ || images_.empty())
                return false;

            const std::size_t start = currentSlot_ ? *currentSlot_ + 1 : 0;
            for (std::size_t slot = start; slot < images_.size(); ++slot)
            {
                if (images_[slot].state == ImageState::Available || images_[slot].state == ImageState::Ready)
                {
                    currentSlot_ = slot;
                    return true;
                }
            }
            return false;
        }

        // Selects the ordered eligible image corresponding to total presentation time; call once per prepared frame before rendering.
        bool SelectByElapsedTime(double elapsedSeconds, double minimumSeconds)
        {
            if (frozen_)
                return currentSlot_.has_value();

            const std::size_t eligibleCount = AvailableCount();
            if (eligibleCount == 0)
                return false;

            std::size_t ordinal = eligibleCount - 1;
            if (minimumSeconds > 0.0 && elapsedSeconds < minimumSeconds)
            {
                const double elapsed = (std::max)(elapsedSeconds, 0.0);
                const double fraction = elapsed / minimumSeconds;
                ordinal = (std::min)(static_cast<std::size_t>(fraction * static_cast<double>(eligibleCount)), eligibleCount - 1);
            }

            for (const Image& image : images_)
            {
                if (image.state != ImageState::Available && image.state != ImageState::Ready)
                    continue;
                if (ordinal == 0)
                {
                    currentSlot_ = image.slot;
                    return true;
                }
                --ordinal;
            }
            return false;
        }

        // Returns the earliest decoded image still needing a GPU upload; call during normal preparation, never during fade-out.
        std::optional<std::size_t> NextUploadCandidate() const
        {
            if (frozen_)
                return std::nullopt;
            for (const Image& image : images_)
            {
                if (image.state == ImageState::Available && image.uploadAttempts < MaxUploadAttempts)
                    return image.slot;
            }
            return std::nullopt;
        }

        // Prepares sequence state at most once for a caller-supplied frame number, allowing independent render/update call paths.
        bool PrepareFrame(std::uint64_t frameNumber)
        {
            if (hasPreparedFrame_ && lastPreparedFrame_ == frameNumber)
                return false;
            hasPreparedFrame_ = true;
            lastPreparedFrame_ = frameNumber;
            return true;
        }

        // Returns the currently selected stable image slot, or no value before any eligible image has been selected.
        std::optional<std::size_t> CurrentSlot() const
        {
            return currentSlot_;
        }

        // Counts decoded/ready images that remain available to playback for the current presentation.
        std::size_t AvailableCount() const
        {
            return static_cast<std::size_t>(std::count_if(images_.begin(), images_.end(), [](const Image& image)
            {
                return image.state == ImageState::Available || image.state == ImageState::Ready;
            }));
        }

        // Returns the immutable slot record for diagnostics and rendering integration, or nullptr for an invalid stable slot.
        const Image* GetImage(std::size_t slot) const
        {
            return slot < images_.size() ? &images_[slot] : nullptr;
        }

        // Reports whether selection is frozen for the active final fade-out.
        bool IsFrozen() const
        {
            return frozen_;
        }

    private:
        // Resolves a stable slot to mutable sequence state without exposing resource ownership.
        Image* Find(std::size_t slot)
        {
            return slot < images_.size() ? &images_[slot] : nullptr;
        }

        std::vector<Image> images_;
        std::optional<std::size_t> currentSlot_;
        std::uint64_t lastPreparedFrame_ = 0;
        bool hasPreparedFrame_ = false;
        bool frozen_ = false;
    };
}
