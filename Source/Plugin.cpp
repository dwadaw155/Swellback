#include <juce_audio_utils/juce_audio_utils.h>
using namespace juce;

struct Swellback : AudioProcessor
{
    AudioBuffer<float> capture, result;
    std::atomic<int> captured { 0 };
    std::atomic<bool> preview { false };
    std::atomic<double> bpm { 120.0 };
    SpinLock lock;
    ValueTree settings { "settings" };
    double sr = 44100.0;
    int previewPos = 0;
    bool wasPlaying = false;

    Swellback() : AudioProcessor (BusesProperties().withInput ("In", AudioChannelSet::stereo())
                                                   .withOutput ("Out", AudioChannelSet::stereo()))
    {
        settings.setProperty ("size", 0.8, nullptr).setProperty ("beats", 4, nullptr)
                .setProperty ("damp", 0.4, nullptr).setProperty ("lowcut", 200, nullptr)
                .setProperty ("level", -3, nullptr);
    }

    void prepareToPlay (double rate, int) override
    {
        if (rate != sr || capture.getNumSamples() == 0)
        {
            sr = rate;
            capture.setSize (2, (int) (sr * 60));   // up to 60 seconds
            captured = 0;
            const SpinLock::ScopedLockType l (lock);
            result.setSize (0, 0);
        }
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        return b.getMainInputChannelSet() == AudioChannelSet::stereo()
            && b.getMainOutputChannelSet() == AudioChannelSet::stereo();
    }

    void processBlock (AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals noDenormals;
        bool playing = false;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
            {
                playing = pos->getIsPlaying();
                if (auto t = pos->getBpm()) bpm = *t;
            }

        if (playing && ! wasPlaying) captured = 0;   // each new play is a new take
        wasPlaying = playing;

        if (playing)
        {
            const int start = captured.load();
            const int n = jmin (buffer.getNumSamples(), capture.getNumSamples() - start);
            for (int ch = 0; ch < 2 && n > 0; ++ch)
                capture.copyFrom (ch, start, buffer, ch, 0, n);
            captured = start + jmax (0, n);
        }

        const SpinLock::ScopedTryLockType l (lock);
        if (l.isLocked() && preview)
        {
            const int n = jmin (buffer.getNumSamples(), result.getNumSamples() - previewPos);
            for (int ch = 0; ch < 2 && n > 0; ++ch)
                buffer.addFrom (ch, 0, result, ch, previewPos, n);
            previewPos += jmax (0, n);
            if (previewPos >= result.getNumSamples()) preview = false;
        }
    }

    // Reverse the selection, reverb it, keep the tail, flip the tail back.
    void render (int from, int to)
    {
        const int len = to - from;
        if (len < 64) return;
        const int tail = (int) (sr * 60.0 / bpm.load() * (double) settings["beats"]);

        AudioBuffer<float> work (2, len + tail);
        work.clear();
        for (int ch = 0; ch < 2; ++ch)
        {
            work.copyFrom (ch, 0, capture, ch, from, len);
            work.reverse (ch, 0, len);
        }

        Reverb verb;
        verb.setSampleRate (sr);
        Reverb::Parameters p;
        p.roomSize = (float) settings["size"];
        p.damping  = (float) settings["damp"];
        p.wetLevel = 1.0f;
        p.dryLevel = 0.0f;
        p.width    = 1.0f;
        verb.setParameters (p);
        verb.processStereo (work.getWritePointer (0), work.getWritePointer (1), work.getNumSamples());

        AudioBuffer<float> out (2, tail);
        for (int ch = 0; ch < 2; ++ch)
        {
            out.copyFrom (ch, 0, work, ch, len, tail);
            out.reverse (ch, 0, tail);
            IIRFilter hp;
            hp.setCoefficients (IIRCoefficients::makeHighPass (sr, (double) settings["lowcut"]));
            hp.processSamples (out.getWritePointer (ch), tail);
        }
        const int fade = jmin (tail, (int) (sr * 0.005));
        out.applyGainRamp (0, fade, 0.0f, 1.0f);
        out.applyGainRamp (tail - fade, fade, 1.0f, 0.0f);
        const float peak = out.getMagnitude (0, tail);
        if (peak > 0.00001f)
            out.applyGain (Decibels::decibelsToGain ((float) settings["level"]) / peak);

        const SpinLock::ScopedLockType l (lock);
        result = std::move (out);
        preview = false;
    }

    void play() { const SpinLock::ScopedLockType l (lock); previewPos = 0; preview = result.getNumSamples() > 0; }

    File exportWav()
    {
        if (result.getNumSamples() == 0) return {};
        auto dir = File::getSpecialLocation (File::userDocumentsDirectory).getChildFile ("Swellback");
        dir.createDirectory();
        auto file = dir.getNonexistentChildFile ("swell_" + String (Time::currentTimeMillis()), ".wav");
        auto stream = file.createOutputStream();
        if (stream == nullptr) return {};
        std::unique_ptr<AudioFormatWriter> writer (WavAudioFormat().createWriterFor (stream.get(), sr, 2, 24, {}, 0));
        if (writer == nullptr) return {};
        stream.release();
        writer->writeFromAudioSampleBuffer (result, 0, result.getNumSamples());
        return file;
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "Swellback"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}
    void getStateInformation (MemoryBlock& d) override
    {
        if (auto xml = settings.createXml()) copyXmlToBinary (*xml, d);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            settings.copyPropertiesFrom (ValueTree::fromXml (*xml), nullptr);
    }
};

struct DragButton : TextButton
{
    std::function<void()> onDragOut;
    DragButton() : TextButton ("DRAG TO FL") {}
    void mouseDrag (const MouseEvent& e) override
    {
        if (e.getDistanceFromDragStart() > 8 && onDragOut) onDragOut();
    }
};

struct Editor : AudioProcessorEditor, DragAndDropContainer, Timer
{
    Swellback& p;
    Slider knobs[5];
    Label labels[5];
    TextButton previewButton { "PREVIEW" };
    DragButton drag;
    Rectangle<int> wave { 20, 20, 560, 150 };
    float selA = 0.0f, selB = 1.0f;
    bool dragging = false;

    Editor (Swellback& s) : AudioProcessorEditor (s), p (s)
    {
        const char* ids[]   = { "size", "beats", "damp", "lowcut", "level" };
        const char* names[] = { "Size", "Length (beats)", "Damping", "Low cut Hz", "Level dB" };
        const double ranges[5][3] = { { 0.1, 0.98, 0.01 }, { 1, 8, 1 }, { 0, 1, 0.01 }, { 20, 1000, 1 }, { -24, 0, 0.5 } };
        for (int i = 0; i < 5; ++i)
        {
            auto& k = knobs[i];
            k.setSliderStyle (Slider::RotaryHorizontalVerticalDrag);
            k.setTextBoxStyle (Slider::TextBoxBelow, false, 70, 18);
            k.setRange (ranges[i][0], ranges[i][1], ranges[i][2]);
            k.getValueObject().referTo (p.settings.getPropertyAsValue (ids[i], nullptr));
            k.onDragEnd = [this] { update(); };
            labels[i].setText (names[i], dontSendNotification);
            labels[i].setJustificationType (Justification::centred);
            addAndMakeVisible (k);
            addAndMakeVisible (labels[i]);
        }
        previewButton.onClick = [this] { update(); p.play(); };
        drag.onDragOut = [this]
        {
            auto f = p.exportWav();
            if (f.existsAsFile()) performExternalDragDropOfFiles ({ f.getFullPathName() }, false, this);
        };
        addAndMakeVisible (previewButton);
        addAndMakeVisible (drag);
        setSize (600, 360);
        startTimerHz (20);
    }

    void update()
    {
        const int n = p.captured.load();
        p.render ((int) (jmin (selA, selB) * n), (int) (jmax (selA, selB) * n));
    }
    float toPos (int x) const { return jlimit (0.0f, 1.0f, (x - wave.getX()) / (float) wave.getWidth()); }
    void mouseDown (const MouseEvent& e) override
    {
        dragging = wave.contains (e.getPosition());
        if (dragging) selA = selB = toPos (e.x);
    }
    void mouseDrag (const MouseEvent& e) override { if (dragging) { selB = toPos (e.x); repaint(); } }
    void mouseUp (const MouseEvent&) override
    {
        if (! dragging) return;
        if (std::abs (selB - selA) < 0.005f) { selA = 0.0f; selB = 1.0f; }   // click = select all
        update();
        repaint();
    }
    void timerCallback() override { repaint(); }

    void paint (Graphics& g) override
    {
        g.fillAll (Colour (0xff16161d));
        g.setColour (Colour (0xff24242f));
        g.fillRect (wave);
        const int n = p.captured.load();
        g.setColour (Colour (0x445eead4));
        g.fillRect (Rectangle<float> (wave.getX() + jmin (selA, selB) * wave.getWidth(), (float) wave.getY(),
                                      std::abs (selB - selA) * wave.getWidth(), (float) wave.getHeight()));
        g.setColour (Colour (0xff5eead4));
        if (n == 0)
            g.drawText ("Press play in FL Studio to capture", wave, Justification::centred);
        else
        {
            const int step = jmax (1, n / wave.getWidth());
            for (int x = 0; x < wave.getWidth(); ++x)
            {
                const int at = (int) ((int64) x * n / wave.getWidth());
                const float h = jmin (1.0f, p.capture.getMagnitude (0, at, jmin (step, n - at))) * 70.0f;
                g.drawVerticalLine (wave.getX() + x, wave.getCentreY() - h, wave.getCentreY() + h + 1.0f);
            }
        }
    }

    void resized() override
    {
        for (int i = 0; i < 5; ++i)
        {
            labels[i].setBounds (20 + i * 112, 180, 112, 20);
            knobs[i].setBounds (20 + i * 112, 200, 112, 90);
        }
        previewButton.setBounds (20, 305, 270, 36);
        drag.setBounds (310, 305, 270, 36);
    }
};

AudioProcessorEditor* Swellback::createEditor() { return new Editor (*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Swellback(); }
