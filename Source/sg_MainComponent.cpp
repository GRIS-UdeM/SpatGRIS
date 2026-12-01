/*
 This file is part of SpatGRIS.

 Developers: Gaël Lane Lépine, Samuel Béland, Olivier Bélanger, Nicolas Masson

 SpatGRIS is free software: you can redistribute it and/or modify
 it under the terms of the GNU General Public License as published by
 the Free Software Foundation, either version 3 of the License, or
 (at your option) any later version.

 SpatGRIS is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 GNU General Public License for more details.

 You should have received a copy of the GNU General Public License
 along with SpatGRIS.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "sg_MainComponent.hpp"

#include "Data/sg_CommandId.hpp"
#include "Data/sg_LegacyLbapPosition.hpp"
#include "Data/sg_constants.hpp"
#include "Misc/sg_DefaultFiles.hpp"
#include "sg_AudioManager.hpp"
#include "sg_ControlPanel.hpp"
#include "sg_FatalError.hpp"
#include "sg_GrisLookAndFeel.hpp"
#include "sg_MainWindow.hpp"
#include "sg_ParallelSpatAlgorithm.hpp"
#include "sg_ScopeGuard.hpp"
#include "sg_TitledComponent.hpp"
#include <Utilities/ValueTreeUtilities.hpp>
#include <map>

namespace gris
{
namespace
{
constexpr auto BUTTON_CANCEL = 0;
constexpr auto BUTTON_OK = 1;
constexpr auto BUTTON_DISCARD = 2;

#if DEBUG_SPEAKER_EDITION
juce::String getJuceArrayString(const juce::Array<output_patch_t> & array)
{
    juce::String arrayString("(");

    for (auto const & item : array)
        arrayString << juce::String(item.get()) << " ";

    arrayString = arrayString.trimEnd();
    arrayString << ")";
    return arrayString;
}
#endif
//==============================================================================
float gainToSpeakerAlpha(float const gain)
{
    static constexpr auto MIN_ALPHA{ 0.1f };
    static constexpr auto MAX_ALPHA{ 1.0f };
    static constexpr auto ALPHA_RANGE{ MAX_ALPHA - MIN_ALPHA };
    static constexpr auto ALPHA_CURVE{ 0.7f };

    static constexpr dbfs_t MIN_DB{ -60.0f };
    static constexpr dbfs_t MAX_DB{ 0.0f };
    static constexpr dbfs_t DB_RANGE{ MAX_DB - MIN_DB };

    auto const clippedGain{ std::clamp(dbfs_t::fromGain(gain), MIN_DB, MAX_DB) };
    // Using abs() because of -ffast-math compiler flag (Projucer Relax IEEE Compliance is Enabled)
    // ratio value can be -0.0f, which makes result nan (and cause problems to SpeakerView)
    auto const ratio{ std::abs((clippedGain - MIN_DB) / DB_RANGE) };
    jassert(ratio >= 0.0f && ratio <= 1.0f);
    auto const result{ std::pow(ratio, ALPHA_CURVE) * ALPHA_RANGE + MIN_ALPHA };

    return result;
}

//==============================================================================
float gainToSourceAlpha(source_index_t const sourceIndex, float const gain)
{
    static constexpr auto RAMP = 0.12f;
    static constexpr auto OFF = 0.0f;
    static constexpr auto ON = 0.8f;
    static constexpr dbfs_t MIN_GAIN{ -80.0f };

    // TODO : static variables bad
    static StrongArray<source_index_t, float, MAX_NUM_SOURCES> lastAlphas{};
    auto & lastAlpha{ lastAlphas[sourceIndex] };

    if (dbfs_t::fromGain(gain) > MIN_GAIN) {
        lastAlpha = ON;
        return lastAlpha;
    }

    if (lastAlpha <= OFF) {
        return OFF;
    }

    lastAlpha = std::max(lastAlpha - RAMP, OFF);
    return lastAlpha;
}

} // namespace

//==============================================================================
MainContentComponent::MainContentComponent(MainWindow & mainWindow,
                                           GrisLookAndFeel & grisLookAndFeel,
                                           SmallGrisLookAndFeel & smallGrisLookAndFeel)
    : mLookAndFeel(grisLookAndFeel)
    , mSmallLookAndFeel(smallGrisLookAndFeel)
    , mMainWindow(mainWindow)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    //==============================================================================
    auto const showSplashScreen = [&]() {
#if NDEBUG
        if (SPLASH_SCREEN_FILE.exists()) {
            auto splashScreen{ std::make_unique<juce::SplashScreen>("SpatGRIS3",
                                                                    juce::ImageFileFormat::loadFrom(SPLASH_SCREEN_FILE),
                                                                    true) };
            splashScreen->deleteAfterDelay(juce::RelativeTime::seconds(3.5), true);
            splashScreen.release();
        }
#endif
    };

    //==============================================================================
    auto const initAppData = [&]() {
        mData.appData = mConfiguration.load();
        if (mData.appData.lastProject.isEmpty())
            mData.appData.lastProject = DEFAULT_PROJECT_FILE.getFullPathName();
        if (mData.appData.lastSpeakerSetup.isEmpty())
            mData.appData.lastSpeakerSetup = DEFAULT_SPEAKER_SETUP_FILE.getFullPathName();
        setOscPort(mData.appData.networkSettings.oscPort);
    };

    //==============================================================================
    auto const initGui = [&]() {
        // Set look and feel
        juce::LookAndFeel::setDefaultLookAndFeel(&grisLookAndFeel);

        // Create the menu bar.
        mMenuBar.reset(new juce::MenuBarComponent(this));
        mMenuBar->setColour(juce::TextButton::textColourOffId, grisLookAndFeel.getLightColour());
        mMenuBar->setColour(juce::TextButton::textColourOnId, grisLookAndFeel.getLightColour());
        mMenuBar->setColour(juce::TextButton::buttonColourId, grisLookAndFeel.getWinBackgroundColour());
        mMenuBar->setColour(juce::TextButton::buttonOnColourId, grisLookAndFeel.getOnColour());
        addAndMakeVisible(mMenuBar.get());

        mSpeakerViewComponent.reset(new SpeakerViewComponent(*this));

        // Box Main
        mMainLayout
            = std::make_unique<LayoutComponent>(LayoutComponent::Orientation::vertical, false, true, grisLookAndFeel);

        // info panel
        mInfoPanel = std::make_unique<InfoPanel>(*this, mLookAndFeel);

        // Control panel
        mControlPanel = std::make_unique<ControlPanel>(*this, mLookAndFeel);
        mControlsSection = std::make_unique<TitledComponent>("Controls", mControlPanel.get(), mLookAndFeel);
        mBinauralInfosComponent = std::make_unique<BinauralInfosComponent>(mLookAndFeel);
        mControlsSection->addAndMakeVisible(mBinauralInfosComponent.get());
        updateControlsSectionTitle();

        // Note : mData.project is not loaded yet at this point. You can't rely on
        // the values it contains.
        // TODO : fix this.
        mControlPanel->setMulticoreDSP(mData.project.useMulticoreDSP);
        mControlPanel->setMulticoreDSPPreset(mData.project.multicoreDSPPreset);
        mControlPanel->setSpatMode(mData.project.spatMode);
        mControlPanel->setSpatMode(mData.project.spatMode);
        mControlPanel->setCubeAttenuationDb(mData.project.mbapDistanceAttenuationData.attenuation);
        mControlPanel->setCubeAttenuationHz(mData.project.mbapDistanceAttenuationData.freq);
        mControlPanel->setStereoMode(mData.appData.stereoMode);
        mControlPanel->setStereoRouting(mData.appData.stereoRouting);

        // Source panel
        mSourcesInnerLayout
            = std::make_unique<LayoutComponent>(LayoutComponent::Orientation::horizontal, true, false, grisLookAndFeel);
        mSourcesOuterLayout = std::make_unique<LayoutComponent>(LayoutComponent::Orientation::horizontal,
                                                                false,
                                                                false,
                                                                grisLookAndFeel);
        mSourcesOuterLayout->addSection(*mSourcesInnerLayout).withRelativeSize(1.0f);
        mSourcesOuterLayout->addSection(mAddRemoveSourcesButton).withChildMinSize();
        mSourcesSection = std::make_unique<TitledComponent>("Sources", mSourcesOuterLayout.get(), grisLookAndFeel);

        // Speaker panel
        mSpeakersLayout
            = std::make_unique<LayoutComponent>(LayoutComponent::Orientation::horizontal, true, false, grisLookAndFeel);
        auto speakerSetupName{ juce::File{ mData.appData.lastSpeakerSetup }.getFileNameWithoutExtension() };
        speakerSetupName = speakerSetupName == "" ? "" : juce::String(" - " + speakerSetupName);
        mSpeakersSection = std::make_unique<TitledComponent>(juce::String("Speakers" + speakerSetupName),
                                                             mSpeakersLayout.get(),
                                                             mLookAndFeel);

        // main sections
        mMainLayout->addSection(mInfoPanel.get()).withChildMinSize().withRightPadding(5);
        mMainLayout->addSection(mSourcesSection.get()).withRelativeSize(1.0f).withRightPadding(5);
        mMainLayout->addSection(mSpeakersSection.get()).withRelativeSize(1.0f).withRightPadding(5);
        mMainLayout->addSection(mControlsSection.get()).withChildMinSize().withBottomPadding(5).withRightPadding(5);

        addAndMakeVisible(mMainLayout.get());

        // Set up the layout and resize bars.
        // Since SpeakerView, there is only one pane in the vertical layout.
        mVerticalLayout.setItemLayout(
            0,
            150.0,
            -1.0,
            -0.565); // right panes must be at least 150 pixels wide, preferably 50% of the total width

        // Default application window size.
        setSize(1285, 610);

        // Restore last vertical divider position and speaker view cam distance.
        // TODO: sashPosition not needed anymore since SpeakerView.
        auto const sashPosition{ mData.appData.sashPosition };
        auto const trueSize{ narrow<int>(std::round(narrow<double>(getWidth() - 3) * std::abs(sashPosition))) };
        mVerticalLayout.setItemPosition(1, trueSize);

        mSpeakerViewComponent->setCameraPosition(mData.appData.cameraPosition);
        handleShowSpeakerViewWindow();
    };

    //==============================================================================
    auto const initProject = [&]() {
        auto const success{ loadProject(mData.appData.lastProject, true) };
        if (!success) {
            if (!loadProject(DEFAULT_PROJECT_FILE, true)) {
                fatalError("Unable to load the default project file.", this);
            }
        }
    };

    //==============================================================================
    auto const initSpeakerSetup = [&]() {
        if (!loadSpeakerSetup(mData.appData.lastSpeakerSetup, LoadSpeakerSetupOption::allowDiscardingUnsavedChanges)) {
            if (!loadSpeakerSetup(DEFAULT_SPEAKER_SETUP_FILE, LoadSpeakerSetupOption::allowDiscardingUnsavedChanges)) {
                fatalError("Unable to load the default speaker setup", this);
            }
        }
    };

    //==============================================================================
    auto const initAudioManager = [&]() {
        auto const & audioSettings{ mData.appData.audioSettings };
        AudioManager::init(audioSettings.deviceType,
                           audioSettings.inputDevice,
                           audioSettings.outputDevice,
                           audioSettings.sampleRate,
                           audioSettings.bufferSize,
                           mData.appData.stereoMode ? tl::make_optional(mData.appData.stereoRouting) : tl::nullopt);
    };

    //==============================================================================
    auto const initAudioProcessor = [&]() {
        mAudioProcessor = std::make_unique<AudioProcessor>();
        juce::ScopedLock const audioLock{ mAudioProcessor->getLock() };
        auto & audioManager{ AudioManager::getInstance() };
        audioManager.registerAudioProcessor(mAudioProcessor.get());
        AudioManager::getInstance().getAudioDeviceManager().addChangeListener(this);
        audioParametersChanged(); // size of buffers not initialized here...
    };

    //==============================================================================
    auto const initCommandManager = [&]() {
        auto & commandManager{ mMainWindow.getApplicationCommandManager() };
        commandManager.registerAllCommandsForTarget(this);
    };

    // Load app config
    showSplashScreen();
    initAppData();

    // TODO one day : initGui tries to set default values to buttons and other such things
    // but a lot of those values are read from the project, which is initialized in initProject
    // later. This means initGui has wrong values for a lot of things and we need to a add
    // gui init stuff inside initProject. We can't trivialy reorder those but I don't remember
    // why.
    initGui();
    initProject();
    initSpeakerSetup();
    initAudioManager();
    initAudioProcessor();

    // (to check the audio interface connection)
    mLastAudioDeviceType = AudioManager::getInstance().getAudioDeviceManager().getCurrentAudioDeviceType();
    mLastAudioOutputDevice = AudioManager::getInstance().getAudioDeviceManager().getCurrentAudioDevice()->getName();
    mLastAudioInputDevice = AudioManager::getInstance().getAudioDeviceManager().getAudioDeviceSetup().inputDeviceName;

    mSpeakersRefreshAsyncUpdater = std::make_unique<SpeakersRefreshAsyncUpdater>(*this);

    // Change the extra speaker view input and output ports if they exist
    mSpeakerViewComponent->initExtraPorts(mData.appData.networkSettings.standaloneSpeakerViewInputPort,
                                          mData.appData.networkSettings.standaloneSpeakerViewOutputPort,
                                          mData.appData.networkSettings.standaloneSpeakerViewOutputAddress);

    // juce::ScopedLock const audioLock{ mAudioProcessor->getLock() };

    startOsc();
    initCommandManager();

    // End layout and start refresh timer.
    resized();
    startTimerHz(24);

    // init buffers properly
    audioParametersChanged();
}

//==============================================================================
MainContentComponent::~MainContentComponent()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    mOscInput.reset();

    {
        juce::ScopedWriteLock const lock{ mLock };

        auto const bounds{ MainWindow::getMainAppWindow()->DocumentWindow::getBounds() };
        mData.appData.windowX = bounds.getX();
        mData.appData.windowY = bounds.getY();
        mData.appData.windowWidth = bounds.getWidth();
        mData.appData.windowHeight = bounds.getHeight();
        mData.appData.sashPosition = mVerticalLayout.getItemCurrentRelativeSize(0);
        mData.appData.cameraPosition = mSpeakerViewComponent->getCameraPosition().getCartesian();

        mConfiguration.save(mData.appData);
    }

    if (isSpeakerViewProcessRunning()) {
        // instead of mSpeakerViewProcess.kill(), we ask SpeakerView to quit itself
        mSpeakerViewComponent->shouldKillSpeakerViewProcess(true);
    }

    mSpeakerViewComponent.reset();
}

//==============================================================================
juce::ApplicationCommandTarget * MainContentComponent::getNextCommandTarget()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    return findFirstTargetParentComponent();
}

//==============================================================================
void MainContentComponent::handleNewProject()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    auto const success{ loadProject(DEFAULT_PROJECT_FILE, false) };
    if (!success) {
        if (!DEFAULT_PROJECT_FILE.existsAsFile()) {
            fatalError("Unable to load the default project file.", this);
        }
        return;
    }
}

//==============================================================================
bool MainContentComponent::loadProject(juce::File const & file, bool const discardCurrentProject)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (!discardCurrentProject) {
        if (!makeSureProjectIsSavedToDisk()) {
            return false;
        }
    }

    auto const displayError = [&](juce::String const & error) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                               "Unable to load SpatGRIS project.",
                                               error,
                                               "OK",
                                               this,
                                               nullptr);
    };

    auto const informSpeakerSetupAlgoHasChanged = [&]() {
        if (mData.speakerSetup.spatMode == SpatMode::invalid)
            return;

        auto const newSpatMode{ mData.project.spatMode == SpatMode::mbap ? SpatMode::mbap : SpatMode::vbap };

        if (newSpatMode == mData.speakerSetup.spatMode)
            return;

        if (mData.speakerSetup.spatMode == SpatMode::mbap && !mData.speakerSetup.isDomeLike()
            && newSpatMode == SpatMode::vbap)
            return;

        const juce::String message{ "Your current speaker setup has been changed to " + spatModeToString(newSpatMode)
                                    + "." };
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::AlertIconType::InfoIcon,
                                               "Modified Speaker Setup",
                                               message,
                                               "Ok",
                                               nullptr);
    };

    if (!file.existsAsFile()) {
        displayError("File \"" + file.getFullPathName() + "\" does not exist.");
        return false;
    }

    juce::XmlDocument xmlDoc{ file };
    auto const mainXmlElem{ xmlDoc.getDocumentElement() };

    if (!mainXmlElem) {
        displayError("File \"" + file.getFullPathName() + "\" is corrupted.\n" + xmlDoc.getLastParseError());
        return false;
    }

    if (mainXmlElem->hasTagName("SpeakerSetup") || mainXmlElem->hasTagName(SpeakerSetup::XmlTags::MAIN_TAG)) {
        // Wrong file type
        displayError("File \"" + file.getFullPathName() + "\" is a Speaker Setup, not a project.");
        return false;
    }

    auto projectData{ ProjectData::fromXml(*mainXmlElem) };
    if (!projectData) {
        auto const version{ SpatGrisVersion::fromString(
            mainXmlElem->getStringAttribute(ProjectData::XmlTags::VERSION)) };
        if (version.compare(SPAT_GRIS_VERSION) > 0) {
            displayError("This project was created using a newer version of SpatGRIS that is not compatible with this "
                         "one.\nPlease upgrade to the latest version.");
            return false;
        }
        // Missing params
        displayError("File \"" + file.getFullPathName()
                     + "\" is missing one more mandatory parameters.\nYour file might be corrupted.");
        return false;
    }

    mIsLoadingSpeakerSetupOrProjectFile = true;

    auto const currentSpatMode{ mData.project.spatMode };

    mData.project = std::move(*projectData);
    mData.appData.lastProject = file.getFullPathName();

    // for project prior to SG 3.1.8 (hybrid is redirected to vbap)
    if (mData.project.spatMode == SpatMode::invalid) {
        mData.project.spatMode = mData.speakerSetup.spatMode;
    }

    // keep spat mode when loading Player
    if (mPlayerWindow != nullptr && file == DEFAULT_PROJECT_FILE) {
        mData.project.spatMode = currentSpatMode;
    }

    if (!discardCurrentProject) {
        informSpeakerSetupAlgoHasChanged();
    }

    setSpatMode(mData.project.spatMode);

    if (mData.project.spatMode == SpatMode::mbap)
        mData.appData.viewSettings.showSpeakerTriplets = false;

    mControlPanel->setMasterGain(mData.project.masterGain);
    mControlPanel->setInterpolation(mData.project.spatGainsInterpolation);
    mControlPanel->setCubeAttenuationBypass(mData.project.mbapDistanceAttenuationData.attenuationBypassState);
    mControlPanel->setCubeAttenuationDb(mData.project.mbapDistanceAttenuationData.attenuation);
    mControlPanel->setCubeAttenuationHz(mData.project.mbapDistanceAttenuationData.freq);
    mControlPanel->setMulticoreDSP(mData.project.useMulticoreDSP);
    mControlPanel->setMulticoreDSPPreset(mData.project.multicoreDSPPreset);

    setMulticoreDSPState(mData.project.useMulticoreDSP);
    setMulticoreDSPPreset(mData.project.multicoreDSPPreset);

    refreshAudioProcessor();
    refreshViewportConfig();
    refreshSourceSlices();

    mIsLoadingSpeakerSetupOrProjectFile = false;

    return true;
}

//==============================================================================
bool MainContentComponent::loadSofaFile(juce::File const & file)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (!file.existsAsFile()) {
        return false;
    }

    mData.appData.binauralSettings.lastSofaFile = file.getFullPathName();
    mData.appData.binauralSettings.useDefaultBinauralProfile = false;
    refreshSpatAlgorithm();
    return true;
}

//==============================================================================
void MainContentComponent::handleOpenProject()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    juce::File const & lastProject{ mData.appData.lastProject };
    juce::File const initialPath{ lastProject.isAChildOf(CURRENT_WORKING_DIR)
                                      ? juce::File::getSpecialLocation(
                                            juce::File::SpecialLocationType::userDocumentsDirectory)
                                      : lastProject };

    juce::FileChooser fc{ "Choose a file to open...", initialPath, "*.xml", true, false, this };

    if (!fc.browseForFileToOpen()) {
        return;
    }

    auto const chosen{ fc.getResult() };

    [[maybe_unused]] auto const success{ loadProject(chosen, false) };
    jassert(success);
}

//==============================================================================
void MainContentComponent::handleSaveProject()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    [[maybe_unused]] auto const success{ saveProject(mData.appData.lastProject) };
}

//==============================================================================
void MainContentComponent::handleSaveProjectAs()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    [[maybe_unused]] auto const success{ saveProject(tl::nullopt) };
}

//==============================================================================
void MainContentComponent::handleOpenSpeakerSetup()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    juce::File const lastSetup{ mData.appData.lastSpeakerSetup };

    auto const initialFile{ lastSetup.isAChildOf(CURRENT_WORKING_DIR)
                                ? juce::File::getSpecialLocation(
                                      juce::File::SpecialLocationType::userDocumentsDirectory)
                                : lastSetup };

    juce::FileChooser fc{ "Choose a file to open...", initialFile, "*.xml", true };

    if (!fc.browseForFileToOpen()) {
        return;
    }

    auto const chosen{ fc.getResult() };
    [[maybe_unused]] auto const success{ loadSpeakerSetup(chosen,
                                                          LoadSpeakerSetupOption::disallowDiscardingUnsavedChanges) };
}

//==============================================================================
void MainContentComponent::handleSaveSpeakerSetupAs()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    [[maybe_unused]] auto const success{ saveSpeakerSetup(tl::nullopt) };
}

//==============================================================================
void MainContentComponent::handleOpenSofaFile()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    juce::File const lastSofa{ mData.appData.binauralSettings.lastSofaFile };

    auto const initialFile{ lastSofa.isAChildOf(CURRENT_WORKING_DIR)
                                ? juce::File::getSpecialLocation(
                                      juce::File::SpecialLocationType::userDocumentsDirectory)
                                : lastSofa };

    juce::FileChooser fc{ "Choose a file to open...", {}, "*.sofa", true };

    if (!fc.browseForFileToOpen()) {
        return;
    }

    auto const chosen{ fc.getResult() };
    [[maybe_unused]] auto const success{ loadSofaFile(chosen) };

    if (success) {
        updateControlsSectionTitle();
    }
}

//==============================================================================
void MainContentComponent::handleSetUseDefaultBinauralProfile()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    mData.appData.binauralSettings.useDefaultBinauralProfile = true;
    updateControlsSectionTitle();
    refreshSpatAlgorithm();
}

//==============================================================================
void MainContentComponent::closeSpeakersConfigurationWindow()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    {
        juce::ScopedReadLock const lock{ mLock };

        auto const savedElement{
            juce::XmlDocument{ juce::File{ mData.appData.lastSpeakerSetup } }.getDocumentElement()
        };
        jassert(savedElement);
        if (!savedElement) {
            return;
        }

        auto savedSpeakerSetup{ SpeakerSetup::fromXml(*savedElement) };
        jassert(savedSpeakerSetup);
        if (!savedSpeakerSetup) {
            return;
        }
    }

    if (!isSpeakerSetupModified()) {
        mEditSpeakersWindow.reset();
        return;
    } else {
        mScopeMessageBox = juce::AlertWindow::showScopedAsync(
            juce::MessageBoxOptions()
                .withIconType(juce::MessageBoxIconType::QuestionIcon)
                .withTitle("Modified Speaker Setup")
                .withMessage("The Speaker Setup has been modified. Do you want to save your changes ?")
                .withButton("Yes", 1)
                .withButton("No", 2)
                .withButton("Cancel", 0),
            [this](int res) { keepSpeakerSetupChangesCallback(res); });
    }
}

//==============================================================================
void MainContentComponent::saveAsEditedSpeakerSetup()
{
    saveSpeakerSetup(tl::nullopt);
}

//==============================================================================
void MainContentComponent::saveEditedSpeakerSetup()
{
    handleSaveSpeakerSetup();
}

//==============================================================================
void MainContentComponent::closePlayerWindow()
{
    mPlayerWindow.reset();
    mData.appData.playerExists = false;
    startOsc();
    handleResetSourcesPositions();
    mAddRemoveSourcesButton.setEnabled(true);
    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::handleShowSpeakerEditWindow()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    if (mEditSpeakersWindow == nullptr) {
        auto const windowName = juce::String{ "Speaker Setup Edition - " }
                                + spatModeToString(mData.speakerSetup.spatMode) + " - "
                                + juce::File{ mData.appData.lastSpeakerSetup }.getFileNameWithoutExtension();
        mEditSpeakersWindow = std::make_unique<EditSpeakersWindow>(windowName, mLookAndFeel, *this, undoManager);
    }
}

//==============================================================================
void MainContentComponent::handleShowPreferences()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    if (mPropertiesWindow == nullptr) {
        mPropertiesWindow.reset(new SettingsWindow{ *this, *mSpeakerViewComponent, mLookAndFeel });
        mPropertiesWindow->centreAroundComponent(this, mPropertiesWindow->getWidth(), mPropertiesWindow->getHeight());
    }
}

//==============================================================================
void MainContentComponent::handleShowOscMonitorWindow()
{
    if (mOscMonitorWindow == nullptr) {
        mOscMonitorWindow = std::make_unique<OscMonitorWindow>(mLogBuffer, *this, mLookAndFeel);
    } else {
        mOscMonitorWindow->toFront(true);
    }
}

//==============================================================================
void MainContentComponent::handleShow2DView()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    if (mFlatViewWindow == nullptr) {
        mFlatViewWindow.reset(new FlatViewWindow{ *this, mLookAndFeel });
    } else {
        mFlatViewWindowRect.setBounds(mFlatViewWindow->getScreenX(),
                                      mFlatViewWindow->getScreenY(),
                                      mFlatViewWindow->getWidth(),
                                      mFlatViewWindow->getHeight());
    }

    if (mFlatViewWindowRect.getWidth() == 0) {
        mFlatViewWindowRect.setBounds(getScreenX() + 22, getScreenY() + 100, 500, 500);
    }

    mFlatViewWindow->setBounds(mFlatViewWindowRect);
    mFlatViewWindow->setResizable(true, true);
    mFlatViewWindow->setUsingNativeTitleBar(true);
    mFlatViewWindow->setVisible(true);
}

//==============================================================================
void MainContentComponent::handleShowPlayerWindow()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (mPlayerWindow) {
        mPlayerWindow->toFront(true);
        return;
    }

    juce::ScopedWriteLock const dataLock{ mLock };

    stopOsc();
    handleResetSourcesPositions();
    refreshAudioProcessor();
    mAddRemoveSourcesButton.setEnabled(false);
    mPlayerWindow = std::make_unique<PlayerWindow>(*this, mLookAndFeel);
    mData.appData.playerExists = true;
    refreshAudioProcessor();

    if (!makeSureProjectIsSavedToDisk()) {
        closePlayerWindow();
    }
}

//==============================================================================
void MainContentComponent::handleShowSpeakerViewWindow()
{
    if (isSpeakerViewProcessRunning()) {
        if (!mSpeakerViewComponent->isSpeakerViewNetworkingRunning()) {
            mSpeakerViewComponent->stopSpeakerViewNetworking();
            mSpeakerViewComponent->startSpeakerViewNetworking();
        }
        mSpeakerViewShouldGrabFocus = true;
        return;
    }

    auto const displayError = [&](juce::String const & title, juce::String const & error) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                               title,
                                               error,
                                               "OK",
                                               this,
                                               nullptr);
    };

    bool speakerViewFirstLaunch{ mData.appData.speakerViewWindowPosition == juce::Point<int>{} };

    mSpeakerViewComponent->stopSpeakerViewNetworking();
    mSpeakerViewComponent->shouldKillSpeakerViewProcess(false);

    juce::StringArray launchCommand;
    auto const spatGrisDirectory{ juce::File::getSpecialLocation(
        juce::File::SpecialLocationType::currentExecutableFile) };
    auto const spatGrisMacOSAppDirectory{ juce::File::getSpecialLocation(
        juce::File::SpecialLocationType::currentApplicationFile) };

    auto const speakerViewExecWindows{ spatGrisDirectory.getSiblingFile("SpeakerView.exe") };
    auto const speakerViewExecMacOS{ spatGrisMacOSAppDirectory.getSiblingFile("SpeakerView.app") };
    auto const speakerViewExecLinux{ spatGrisDirectory.getSiblingFile("SpeakerView.x86_64") };
    auto const speakerViewPckWindowsAndLinux{ spatGrisDirectory.getSiblingFile("SpeakerView.pck") };

    bool speakerViewExecExists{};
    bool speakerViewPckExists{ speakerViewPckWindowsAndLinux.existsAsFile() };

    if (speakerViewExecWindows.existsAsFile()) {
        launchCommand.add(speakerViewExecWindows.getFullPathName());
        speakerViewExecExists = true;
    } else if (speakerViewExecMacOS.exists()) {
        launchCommand.add("/usr/bin/open");
        launchCommand.add(speakerViewExecMacOS.getFullPathName());
        launchCommand.add("--args");
        speakerViewExecExists = true;
        speakerViewPckExists = true;
    } else if (speakerViewExecLinux.existsAsFile()) {
        // TODO: test if SpeakerView is in the PATH
        launchCommand.add(speakerViewExecLinux.getFullPathName());
        speakerViewExecExists = true;
    }

    if (!speakerViewExecExists) {
        const juce::String title{ "Unable to find SpeakerView executable." };
        const juce::String message{ "Make sure the SpeakerView executable is in the same folder as SpatGris." };
        displayError(title, message);
        return;
    }

    if (!speakerViewPckExists) {
        const juce::String title{ "Unable to find SpeakerView pck file." };
        const juce::String message{ "Make sure the SpeakerView.pck file is in the same folder as SpatGris." };
        displayError(title, message);
        return;
    }

    launchCommand.add("--");
    launchCommand.add("launchedBySG=true");

    if (speakerViewFirstLaunch) {
        launchCommand.add(juce::String("firstLaunchBySG=true"));
    } else {
        launchCommand.add(juce::String("firstLaunchBySG=false"));
    }

    // SpeakerView window position
    if (mData.appData.speakerViewWindowPosition != juce::Point<int>{}) {
        auto xPos{ juce::String(mData.appData.speakerViewWindowPosition.getX()) };
        auto yPos{ juce::String(mData.appData.speakerViewWindowPosition.getY()) };
        launchCommand.add(juce::String("winPosition=" + xPos + "," + yPos));
    }

    // SpeakerView window size
    if (mData.appData.speakerViewWindowSize != juce::Point<int>{}) {
        auto xSize{ juce::String(mData.appData.speakerViewWindowSize.getX()) };
        auto ySize{ juce::String(mData.appData.speakerViewWindowSize.getY()) };
        launchCommand.add(juce::String("winSize=" + xSize + "," + ySize));
    }

    // SpeakerView camera position
    auto const camPos{ mSpeakerViewComponent->getCameraPosition().getPolar() };
    auto azi = -camPos.azimuth; // azimuth is inverted in SpeakerView
    auto aziDeg = juce::radiansToDegrees(azi.get());
    auto elev = camPos.elevation;
    auto elevDeg = juce::radiansToDegrees(elev.get());
    elevDeg = std::clamp(elevDeg, -89.0f, 89.0f);
    auto len = camPos.length * 10.0f;
    len = std::clamp(len, 6.0f, 70.0f);

    juce::String cmd;
    if (std::isnan(azi.get()) || std::isnan(elev.get()) || std::isnan(len)) {
        cmd = juce::String("camPos=45.0,45.0,20.0");
    } else {
        cmd = juce::String("camPos=" + juce::String(aziDeg) + "," + juce::String(elevDeg) + "," + juce::String(len));
    }

    launchCommand.add(cmd);

    auto res{ mSpeakerViewProcess.start(launchCommand) };
    jassert(res);

    // Start SpeakerView networking
    if (res) {
        mSpeakerViewComponent->startSpeakerViewNetworking();
    }
}

//==============================================================================
void MainContentComponent::handleKeepSpeakerViewWindowOnTop()
{
    mData.appData.viewSettings.keepSpeakerViewWindowOnTop = !mData.appData.viewSettings.keepSpeakerViewWindowOnTop;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowHall()
{
    mData.appData.viewSettings.showHall = !mData.appData.viewSettings.showHall;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowAbout()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (!mAboutWindow) {
        mAboutWindow.reset(new AboutWindow{ "About SpatGRIS", mLookAndFeel, *this });
    }
}

//==============================================================================
void MainContentComponent::handleOpenManualEN()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (MANUAL_FILE_EN.exists()) {
        juce::Process::openDocument("file:" + MANUAL_FILE_EN.getFullPathName(), juce::String());
    }
}

//==============================================================================
void MainContentComponent::handleOpenManualFR()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (MANUAL_FILE_FR.exists()) {
        juce::Process::openDocument("file:" + MANUAL_FILE_FR.getFullPathName(), juce::String());
    }
}

//==============================================================================
void MainContentComponent::masterGainChanged(dbfs_t const gain)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.project.masterGain = gain;
    mControlPanel->setMasterGain(gain);

    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::interpolationChanged(float const interpolation)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.project.spatGainsInterpolation = interpolation;
    mControlPanel->setInterpolation(interpolation);

    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::setSpatMode(SpatMode const spatMode)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (spatMode != SpatMode::mbap && !mData.speakerSetup.isDomeLike()) {
        mScopeMessageBox = juce::AlertWindow::showScopedAsync(
            juce::MessageBoxOptions()
                .withIconType(juce::AlertWindow::InfoIcon)
                .withTitle("Converting to DOME")
                .withMessage("A CUBE speaker setup will be converted to a DOME structure.\nThis "
                             "will not affect the original file.")
                .withButton("Ok", 1)
                .withButton("Cancel", 0),
            [this](int res) { ensureVbapIsDomeLikeCallback(res); });
    } else {
        applySpatModeChange(spatMode);
    }
}

//==============================================================================
void MainContentComponent::applySpatModeChange(SpatMode const spatMode)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto newSpatMode{ spatMode };

    // Speaker setup must be Dome or Cube, never Hybrid
    mData.speakerSetup.spatMode = newSpatMode == SpatMode::mbap ? SpatMode::mbap : SpatMode::vbap;
    if (!mIsLoadingSpeakerSetupOrProjectFile || mData.speakerSetup.speakerSetupValueTree.hasProperty(SPAT_MODE))
        mData.speakerSetup.speakerSetupValueTree.setProperty(SPAT_MODE, spatModeToString(spatMode), nullptr);
    mData.project.spatMode = newSpatMode;
    mControlPanel->setSpatMode(newSpatMode);
    setTitles();
    refreshSpeakers();
}

//==============================================================================
void MainContentComponent::applySavePlayerProject(juce::File file)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto const content{ mData.project.toXml() };
    auto const success{ content->writeTo(file) };
    jassert(success);

    if (success) {
        mData.appData.lastProject = file.getFullPathName();
    }

    setTitles();
    if (mPlayerWindow != nullptr) {
        mPlayerWindow->makeSaveButtonBlink();
    }
}

//==============================================================================
void MainContentComponent::setMulticoreDSPState(const bool state)
{
    mData.project.useMulticoreDSP = state;
    refreshSpatAlgorithm();
}

//==============================================================================
void MainContentComponent::setMulticoreDSPPreset(int preset)
{
    mData.project.multicoreDSPPreset = preset;
    // no need to refresh the spat algorithm for this. It only sets worker thread waiting policy.
    SpinSleepWait::setPerformancePreset(preset);
}

//==============================================================================
void MainContentComponent::setStereoMode(tl::optional<StereoMode> const stereoMode)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.appData.viewSettings.showSpeakerTriplets = false;
    mData.appData.stereoMode = stereoMode;

    updateControlsSectionTitle();

    AudioManager::getInstance().setStereoRouting(stereoMode ? tl::make_optional(mData.appData.stereoRouting)
                                                            : tl::nullopt);

    refreshSpatAlgorithm();
    refreshSpeakerSlices();
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::setStereoRouting(StereoRouting const & routing)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.appData.stereoRouting = routing;
    AudioManager::getInstance().setStereoRouting(mData.appData.stereoMode ? tl::make_optional(routing) : tl::nullopt);
}

//==============================================================================
void MainContentComponent::updateControlsSectionTitle()
{
    if (mData.appData.stereoMode == StereoMode::hrtf) {
        auto sofaFilename{ juce::File(mData.appData.binauralSettings.lastSofaFile).getFileName() };
        auto title{ mData.appData.binauralSettings.useDefaultBinauralProfile || sofaFilename.isEmpty()
                        ? juce::String(" - Default Profile")
                        : juce::String(" SOFA file - ") + sofaFilename };
        mBinauralInfosComponent->setBinauralFileName(juce::String("Binaural") + title);
    } else {
        mBinauralInfosComponent->setBinauralFileName("");
        mBinauralInfosComponent->showSpinningWheel(false);
    }
}

//==============================================================================
void MainContentComponent::cubeAttenuationDbChanged(dbfs_t const value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.project.mbapDistanceAttenuationData.attenuation = value;
    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::cubeAttenuationHzChanged(hz_t const value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.project.mbapDistanceAttenuationData.freq = value;
    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::cubeAttenuationBypassState(AttenuationBypassSate state)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.project.mbapDistanceAttenuationData.attenuationBypassState = state;
    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::numSourcesChanged(int const numSources)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    jassert(numSources >= 1 && numSources <= MAX_NUM_SOURCES);
    juce::ScopedWriteLock const lock{ mLock };

    if (numSources > mData.project.sources.size()) {
        source_index_t const firstNewIndex{ mData.project.sources.size() + 1 };
        source_index_t const lastNewIndex{ numSources };
        const auto numSourcesToAdd{ numSources - mData.project.sources.size() };

        for (int i{}; i < numSourcesToAdd; ++i) {
            std::optional<source_index_t> sourceIndex;
            std::optional<int> index{};

            // Get first available source index
            for (source_index_t j{ 1 }; mData.project.ordering.contains(j); ++j) {
                index = j.get();
            }

            addSource(sourceIndex, *index);
        }
    } else if (numSources < mData.project.sources.size()) {
        // remove some inputs
        while (mData.project.sources.size() > numSources) {
            source_index_t const index{ mData.project.ordering.getLast() };
            removeSource(index);
        }
    }

    refreshAudioProcessor();
    audioParametersChanged(); // Make sure the size of the buffers does not reset to MAX_NUM_SAMPLES
    refreshSourceSlices();
    unfocusAllComponents();
}

//==============================================================================
void MainContentComponent::generalMuteButtonPressed()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto const newSliceState{ mControlPanel->getGeneralMuteButtonState() == GeneralMuteButton::State::allUnmuted
                                  ? SliceState::muted
                                  : SliceState::normal };
    auto const newGeneralMuteButtonState{ mControlPanel->getGeneralMuteButtonState()
                                                  == GeneralMuteButton::State::allUnmuted
                                              ? GeneralMuteButton::State::allMuted
                                              : GeneralMuteButton::State::allUnmuted };
    auto const generalMute{ newGeneralMuteButtonState == GeneralMuteButton::State::allMuted };

    mControlPanel->setGeneralMuteButtonState(newGeneralMuteButtonState);
    for (auto const outputPatch : mData.speakerSetup.ordering) {
        mData.speakerSetup.speakers[outputPatch].state = newSliceState;
    }
    mData.speakerSetup.generalMute = generalMute;
    mData.speakerSetup.speakerSetupValueTree.setProperty(GENERAL_MUTE, generalMute, nullptr);
    updateSpeakerSetupValueTree();

    refreshAudioProcessor();
    refreshSpeakerSlices();
}

//==============================================================================
void MainContentComponent::recordButtonPressed()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    if (AudioManager::getInstance().isRecording()) {
        AudioManager::getInstance().stopRecording();
        mControlPanel->setRecordButtonState(RecordButton::State::ready);
        return;
    }

    if (mPrepareToRecordWindow) {
        return;
    }

    mPrepareToRecordWindow = std::make_unique<PrepareToRecordWindow>(mData.appData.lastRecordingDirectory,
                                                                     mData.appData.recordingOptions,
                                                                     *this,
                                                                     mLookAndFeel);
}

//==============================================================================
juce::Component * MainContentComponent::getControlsComponent() const
{
    return mMainLayout.get();
}

//==============================================================================
void MainContentComponent::handleShowSourceNumbers()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSourceNumbers };
    var = !var;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSpeakerNumbers()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    {
        juce::ScopedWriteLock const lock{ mLock };

        auto & var{ mData.appData.viewSettings.showSpeakerNumbers };
        var = !var;
    }
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSpeakers()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    {
        juce::ScopedWriteLock const lock{ mLock };

        auto & var{ mData.appData.viewSettings.showSpeakers };
        var = !var;
    }
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowTriplets()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const readLock{ mLock };

    auto const newState{ !mData.appData.viewSettings.showSpeakerTriplets };
    if (newState && !mAudioProcessor->getSpatAlgorithm()->hasTriplets()) {
        jassertfalse;
        return;
    }

    juce::ScopedWriteLock const writeLock{ mLock };
    mData.appData.viewSettings.showSpeakerTriplets = newState;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSourceLevel()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSourceActivity };
    var = !var;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSpeakerLevel()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSpeakerLevels };
    var = !var;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSphere()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSphereOrCube };
    var = !var;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleResetSourcesPositions()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    juce::ScopedWriteLock const lock{ mLock };

    auto & spatAlgorithm{ *mAudioProcessor->getSpatAlgorithm() };
    for (auto const source : mData.project.sources) {
        // reset positions
        source.value->position = tl::nullopt;

        // reset 3d and 2d views
        clearSourceViewportData(source.key);

        // spatData
        spatAlgorithm.updateSpatData(source.key, *source.value);
    }

    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::clearSourceViewportData(source_index_t const sourceIndex)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    // updatePeaks() skips sources without a position, so the views would keep showing the last pushed data: push an
    // empty one to make the source disappear.
    auto & viewPortData{ mSpeakerViewComponent->getData() };
    if (viewPortData.hotSourcesDataUpdaters.contains(sourceIndex)) {
        // reset 3d view
        auto & exchanger{ viewPortData.hotSourcesDataUpdaters[sourceIndex] };
        auto * sourceTicket{ exchanger.acquire() };
        sourceTicket->get() = tl::nullopt;
        exchanger.setMostRecent(sourceTicket);
    }

    if (mFlatViewWindow) {
        // reset 2d view
        auto & exchanger{ mFlatViewWindow->getSourceDataQueues()[sourceIndex] };
        auto * sourceTicket{ exchanger.acquire() };
        sourceTicket->get() = tl::nullopt;
        exchanger.setMostRecent(sourceTicket);
    }
}

//==============================================================================
void MainContentComponent::handleResetMeterClipping()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    for (auto const & slice : mSourceSliceComponents) {
        slice.value->resetClipping();
    }
    for (auto const & slice : mSpeakerSliceComponents) {
        slice.value->resetClipping();
    }
    for (auto const & slice : mStereoSliceComponents) {
        slice->resetClipping();
    }
}

//==============================================================================
void MainContentComponent::handleColorizeInputs()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    float hue{};
    auto const inc{ 1.0f / static_cast<float>(mData.project.sources.size() + 1) };
    for (auto const & source : mData.project.sources) {
        auto const colour{ juce::Colour::fromHSV(hue, 1, 0.75, 1.0f) };
        source.value->colour = colour;
        mSourceSliceComponents[source.key].setSourceColour(colour);
        hue += inc;
    }
}

//==============================================================================
// Command manager methods.
void MainContentComponent::getAllCommands(juce::Array<juce::CommandID> & commands)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    constexpr std::array<CommandId, 33> ids{ CommandId::newProjectId,
                                             CommandId::openProjectId,
                                             CommandId::saveProjectId,
                                             CommandId::saveProjectAsId,
                                             CommandId::openSpeakerSetupId,
                                             CommandId::saveSpeakerSetupId,
                                             CommandId::saveSpeakerSetupAsId,
                                             CommandId::openSofaFileId,
                                             CommandId::setUseDefaultBinauralProfile,
                                             CommandId::showSpeakerEditId,
                                             CommandId::show2DViewId,
                                             CommandId::showPlayerWindowId,
                                             CommandId::showOscMonitorId,
                                             CommandId::showSpeakerViewId,
                                             CommandId::keepSpeakerViewOnTopId,
                                             CommandId::showHallId,
                                             CommandId::showSourceNumbersId,
                                             CommandId::showSpeakerNumbersId,
                                             CommandId::showSpeakersId,
                                             CommandId::showTripletsId,
                                             CommandId::showSourceActivityId,
                                             CommandId::showSpeakerActivityId,
                                             CommandId::showSphereId,
                                             CommandId::colorizeInputsId,
                                             CommandId::resetInputPosId,
                                             CommandId::resetMeterClipping,
                                             CommandId::muteAllSpeakers,
                                             CommandId::openSettingsWindowId,
                                             CommandId::quitId,
                                             CommandId::aboutId,
                                             CommandId::openManualENId,
                                             CommandId::openManualFRId,
                                             CommandId::playerPlayStopId };

    commands.addArray(ids.data(), narrow<int>(ids.size()));

    auto const addTemplate = [&](auto const & templates) {
        for (auto const & speakerTemplate : templates) {
            commands.add(speakerTemplate.commandId);
        }
    };

    auto const addProjectTemplate = [&](auto const & templates) {
        for (auto const & projectTemplate : templates) {
            commands.add(projectTemplate.commandId);
        }
    };

    addTemplate(SPEAKER_SETUP_TEMPLATES.dome);
    addTemplate(SPEAKER_SETUP_TEMPLATES.domeSurround);
    addTemplate(SPEAKER_SETUP_TEMPLATES.cube);
    addProjectTemplate(PROJECT_TEMPLATES.dome);
    addProjectTemplate(PROJECT_TEMPLATES.cube);
    addProjectTemplate(PROJECT_TEMPLATES.hybrid);
}

//==============================================================================
void MainContentComponent::getCommandInfo(juce::CommandID const commandId, juce::ApplicationCommandInfo & result)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    const juce::String generalCategory("General");

    switch (commandId) {
    case CommandId::newProjectId:
        result.setInfo("New Project", "Close the current project and open the default.", generalCategory, 0);
        result.addDefaultKeypress('N', juce::ModifierKeys::commandModifier);
        return;
    case CommandId::openProjectId:
        result.setInfo("Open Project", "Choose a new project on disk.", generalCategory, 0);
        result.addDefaultKeypress('O', juce::ModifierKeys::commandModifier);
        return;
    case CommandId::saveProjectId:
        result.setInfo("Save Project", "Save the current project on disk.", generalCategory, 0);
        result.addDefaultKeypress('S', juce::ModifierKeys::commandModifier);
        result.setActive(isProjectModified());
        return;
    case CommandId::saveProjectAsId:
        result.setInfo("Save Project As...", "Save the current project under a new name on disk.", generalCategory, 0);
        result.addDefaultKeypress('S', juce::ModifierKeys::shiftModifier | juce::ModifierKeys::commandModifier);
        return;
    case CommandId::openSpeakerSetupId:
        result.setInfo("Open Speaker Setup", "Choose a new speaker setup on disk.", generalCategory, 0);
        result.addDefaultKeypress('L', juce::ModifierKeys::commandModifier);
        return;
    case CommandId::saveSpeakerSetupId:
        result.setInfo("Save Speaker Setup", "Save the current speaker setup on disk.", generalCategory, 0);
        result.addDefaultKeypress('E', juce::ModifierKeys::commandModifier);
        result.setActive(isSpeakerSetupModified());
        return;
    case CommandId::saveSpeakerSetupAsId:
        result.setInfo("Save Speaker Setup As...",
                       "Save the current speaker setup under a new name on disk.",
                       generalCategory,
                       0);
        result.addDefaultKeypress('E', juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier);
        return;
    case CommandId::openSofaFileId:
        result.setInfo("Open Binaural SOFA file", "Choose a SOFA file on disk", generalCategory, 0);
        result.addDefaultKeypress('B', juce::ModifierKeys::commandModifier);
        return;
    case CommandId::setUseDefaultBinauralProfile:
        result.setInfo("Use Default Binaural Profile",
                       "Use SAF default HRIRs for binaural rendering",
                       generalCategory,
                       0);
        return;
    case CommandId::showSpeakerEditId:
        result.setInfo("Speaker Setup Edition", "Edit the current speaker setup.", generalCategory, 0);
        result.addDefaultKeypress('W', juce::ModifierKeys::altModifier);
        return;
    case CommandId::show2DViewId:
        result.setInfo("Show 2D View", "Show the 2D action window.", generalCategory, 0);
        result.addDefaultKeypress('D', juce::ModifierKeys::altModifier);
        return;
    case CommandId::showPlayerWindowId:
        result.setInfo("Show Player View", "Show the player window.", generalCategory, 0);
        result.addDefaultKeypress('P', juce::ModifierKeys::altModifier);
        return;
    case CommandId::showOscMonitorId:
        result.setInfo("Show OSC monitor", "Show the OSC monitor window", generalCategory, 0);
        return;
    case CommandId::showSpeakerViewId:
        result.setInfo("Show Speaker View", "Show the speaker window.", generalCategory, 0);
        result.addDefaultKeypress('V', juce::ModifierKeys::altModifier);
        return;
    case CommandId::keepSpeakerViewOnTopId:
        result.setInfo("Keep SpeakerView on Top",
                       "Keep the speaker window on top of other windows when SpatGris has focus.",
                       generalCategory,
                       0);
        result.addDefaultKeypress('V', juce::ModifierKeys::altModifier | juce::ModifierKeys::shiftModifier);
        result.setTicked(mData.appData.viewSettings.keepSpeakerViewWindowOnTop);
        return;
    case CommandId::showHallId:
        result.setInfo("Show Hall", "Show the hall in the speaker view.", generalCategory, 0);
        result.addDefaultKeypress('H', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showHall);
        return;
    case CommandId::showSourceNumbersId:
        result.setInfo("Show Source Numbers", "Show source numbers on the 3D view.", generalCategory, 0);
        result.addDefaultKeypress('N', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showSourceNumbers);
        return;
    case CommandId::showSpeakerNumbersId:
        result.setInfo("Show Speaker Numbers", "Show speaker numbers on the 3D view.", generalCategory, 0);
        result.addDefaultKeypress('Z', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showSpeakerNumbers);
        return;
    case CommandId::showSpeakersId:
        result.setInfo("Show Speakers", "Show speakers on the 3D view.", generalCategory, 0);
        result.addDefaultKeypress('S', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showSpeakers);
        return;
    case CommandId::showTripletsId:
        result.setInfo("Show Speaker Triplets", "Show speaker triplets on the 3D view.", generalCategory, 0);
        result.addDefaultKeypress('T', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showSpeakerTriplets);
        result.setActive(mAudioProcessor->getSpatAlgorithm()->hasTriplets());
        return;
    case CommandId::showSourceActivityId:
        result.setInfo("Show Source Activity", "Activate brightness on sources on the 3D view.", generalCategory, 0);
        result.addDefaultKeypress('A', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showSourceActivity);
        return;
    case CommandId::showSpeakerActivityId:
        result.setInfo("Show Speaker Level", "Activate brightness on speakers on the 3D view.", generalCategory, 0);
        result.addDefaultKeypress('L', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showSpeakerLevels);
        return;
    case CommandId::showSphereId:
        result.setInfo("Show Sphere/Cube", "Show the sphere on the 3D view.", generalCategory, 0);
        result.addDefaultKeypress('O', juce::ModifierKeys::altModifier);
        result.setTicked(mData.appData.viewSettings.showSphereOrCube);
        return;
    case CommandId::colorizeInputsId:
        result.setInfo("Colorize Sources",
                       "Spread the colour of the sources over the colour range.",
                       generalCategory,
                       0);
        result.addDefaultKeypress('C', juce::ModifierKeys::altModifier);
        return;
    case CommandId::resetInputPosId:
        result.setInfo("Reset Sources Positions", "Reset the positions of the input sources.", generalCategory, 0);
        result.addDefaultKeypress('R', juce::ModifierKeys::altModifier);
        return;
    case CommandId::resetMeterClipping:
        result.setInfo("Reset Meter Clipping", "Reset clipping for all meters.", generalCategory, 0);
        result.addDefaultKeypress('M', juce::ModifierKeys::altModifier);
        return;
    case CommandId::muteAllSpeakers:
        result.setInfo("Mute/Unmute All Speakers", "Mute or unmute all speakers.", generalCategory, 0);
        result.addDefaultKeypress('Q', juce::ModifierKeys::altModifier);
        return;
    case CommandId::openSettingsWindowId:
        result.setInfo("Settings...", "Open the settings window.", generalCategory, 0);
        result.addDefaultKeypress(',', juce::ModifierKeys::commandModifier);
        return;
    case CommandId::quitId:
        result.setInfo("Quit", "Quit the SpatGRIS.", generalCategory, 0);
        result.addDefaultKeypress('Q', juce::ModifierKeys::commandModifier);
        return;
    case CommandId::aboutId:
        result.setInfo("About SpatGRIS", "Open the about window.", generalCategory, 0);
        return;
    case CommandId::openManualENId:
        result.setInfo("Open Documentation (EN)", "Open the manual in pdf viewer.", generalCategory, 0);
        return;
    case CommandId::openManualFRId:
        result.setInfo("Ouvrir Documentation (FR)", "Ouvrir le manuel dans le lecteur pdf.", generalCategory, 0);
        return;
    case CommandId::playerPlayStopId:
        result.setInfo("Play Stop", "Play or Stop Player Playback", generalCategory, 0);
        result.addDefaultKeypress(juce::KeyPress::spaceKey, juce::ModifierKeys::noModifiers);
        return;
    }

    // probably a template
    auto const templateInfo{ commandIdToTemplate(commandId) };
    jassert(templateInfo);
    auto const longName{ juce::String{ "Open template " } + templateInfo->name };
    result.setInfo(longName, templateInfo->name, generalCategory, 0);
}

//==============================================================================
bool MainContentComponent::perform(InvocationInfo const & info)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (MainWindow::getMainAppWindow()) {
        switch (info.commandID) {
        case CommandId::newProjectId:
            handleNewProject();
            break;
        case CommandId::openProjectId:
            handleOpenProject();
            break;
        case CommandId::saveProjectId:
            handleSaveProject();
            break;
        case CommandId::saveProjectAsId:
            handleSaveProjectAs();
            break;
        case CommandId::openSpeakerSetupId:
            handleOpenSpeakerSetup();
            break;
        case CommandId::saveSpeakerSetupId:
            handleSaveSpeakerSetup();
            break;
        case CommandId::saveSpeakerSetupAsId:
            handleSaveSpeakerSetupAs();
            break;
        case CommandId::openSofaFileId:
            handleOpenSofaFile();
            break;
        case CommandId::setUseDefaultBinauralProfile:
            handleSetUseDefaultBinauralProfile();
            break;
        case CommandId::showSpeakerEditId:
            handleShowSpeakerEditWindow();
            break;
        case CommandId::show2DViewId:
            handleShow2DView();
            break;
        case CommandId::showPlayerWindowId:
            handleShowPlayerWindow();
            break;
        case CommandId::showOscMonitorId:
            handleShowOscMonitorWindow();
            break;
        case CommandId::showSpeakerViewId:
            handleShowSpeakerViewWindow();
            break;
        case CommandId::keepSpeakerViewOnTopId:
            handleKeepSpeakerViewWindowOnTop();
            break;
        case CommandId::showHallId:
            handleShowHall();
            break;
        case CommandId::showSourceNumbersId:
            handleShowSourceNumbers();
            break;
        case CommandId::showSpeakerNumbersId:
            handleShowSpeakerNumbers();
            break;
        case CommandId::showSpeakersId:
            handleShowSpeakers();
            break;
        case CommandId::showTripletsId:
            handleShowTriplets();
            break;
        case CommandId::showSourceActivityId:
            handleShowSourceLevel();
            break;
        case CommandId::showSpeakerActivityId:
            handleShowSpeakerLevel();
            break;
        case CommandId::showSphereId:
            handleShowSphere();
            break;
        case CommandId::colorizeInputsId:
            handleColorizeInputs();
            break;
        case CommandId::resetInputPosId:
            handleResetSourcesPositions();
            break;
        case CommandId::resetMeterClipping:
            handleResetMeterClipping();
            break;
        case CommandId::muteAllSpeakers:
            generalMuteButtonPressed();
            break;
        case CommandId::openSettingsWindowId:
            handleShowPreferences();
            break;
        case CommandId::quitId:
            dynamic_cast<MainWindow *>(&mMainWindow)->closeButtonPressed();
            break;
        case CommandId::aboutId:
            handleShowAbout();
            break;
        case CommandId::openManualENId:
            handleOpenManualEN();
            break;
        case CommandId::openManualFRId:
            handleOpenManualFR();
            break;
        case CommandId::playerPlayStopId:
            handlePlayerPlayStop();
            break;
        default:
            // open a template
            auto const templateInfo{ commandIdToTemplate(info.commandID) };
            if (!templateInfo) {
                return false;
            }
            if (templateInfo->path.isAChildOf(SPEAKER_TEMPLATES_DIR)) {
                loadSpeakerSetup(templateInfo->path, LoadSpeakerSetupOption::disallowDiscardingUnsavedChanges);
                break;
            }
            jassert(templateInfo->path.isAChildOf(PROJECT_TEMPLATES_DIR));
            loadProject(templateInfo->path, false);
            break;
        }
    }
    return true;
}

//==============================================================================
void MainContentComponent::audioParametersChanged()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedLock const audioLock{ mAudioProcessor->getLock() };

    auto * currentAudioDevice{ AudioManager::getInstance().getAudioDeviceManager().getCurrentAudioDevice() };

    auto * deviceTypeObject{ AudioManager::getInstance().getAudioDeviceManager().getCurrentDeviceTypeObject() };
    jassert(deviceTypeObject);
    deviceTypeObject->scanForDevices();

    auto currentAudioDeviceType = AudioManager::getInstance().getAudioDeviceManager().getCurrentAudioDeviceType();
    juce::String currentAudioOutputDevice{};
    juce::String currentAudioInputDevice{};
    if (currentAudioDevice != nullptr) {
        currentAudioOutputDevice = currentAudioDevice->getName();
        currentAudioInputDevice
            = AudioManager::getInstance().getAudioDeviceManager().getAudioDeviceSetup().inputDeviceName;
    }

    auto const & deviceTypes{ AudioManager::getInstance().getAudioDeviceManager().getAvailableDeviceTypes() };
    juce::StringArray resultInputDevices{};
    juce::StringArray resultOutputDevices{};
    for (auto const * deviceType : deviceTypes) {
        if (deviceType->getTypeName().compare(currentAudioDeviceType) == 0) {
            resultInputDevices = deviceType->getDeviceNames(true);
            resultOutputDevices = deviceType->getDeviceNames(false);
        }
    }

    if ((mLastAudioOutputDevice.isNotEmpty() && !resultOutputDevices.contains(mLastAudioOutputDevice))
        || (mLastAudioInputDevice.isNotEmpty() && !resultInputDevices.contains(currentAudioInputDevice))) {
        if (currentAudioDevice != nullptr) {
            if (currentAudioDevice->isPlaying()) {
                currentAudioDevice->close();
                juce::String msg{
                    juce::String("The audio engine has been closed to prevent feedback.\n")
                    + juce::String(
                        "Selecting desired audio input or ouptut in the Settings will automatically activate it.\n")
                    + juce::String("The audio output will remain muted. Remember to unmute it afterwards.")
                };
                juce::AlertWindow::showAsync(juce::MessageBoxOptions()
                                                 .withIconType(juce::MessageBoxIconType::WarningIcon)
                                                 .withTitle("Audio Device Connection Lost")
                                                 .withMessage(msg)
                                                 .withButton("Cancel", 1)
                                                 .withButton("Settings", 0),
                                             [this](int res) { audioDeviceConnectionLostCallback(res); });
                generalMuteButtonPressed();
            }
        }
    }
    mLastAudioDeviceType = currentAudioDeviceType;
    mLastAudioOutputDevice = currentAudioOutputDevice;
    mLastAudioInputDevice = currentAudioInputDevice;

    if (currentAudioDevice) {
        auto const deviceTypeName{ currentAudioDevice->getTypeName() };
        auto const setup{ AudioManager::getInstance().getAudioDeviceManager().getAudioDeviceSetup() };

        auto const sampleRate{ currentAudioDevice->getCurrentSampleRate() };
        auto const bufferSize{ currentAudioDevice->getCurrentBufferSizeSamples() };
        auto const inputCount{ currentAudioDevice->getActiveInputChannels().countNumberOfSetBits() };
        auto const outputCount{ currentAudioDevice->getActiveOutputChannels().countNumberOfSetBits() };

        juce::ScopedWriteLock const lock{ mLock };

        mData.appData.audioSettings.sampleRate = setup.sampleRate;
        mData.appData.audioSettings.bufferSize = setup.bufferSize;
        mData.appData.audioSettings.deviceType = deviceTypeName;
        mData.appData.audioSettings.inputDevice = setup.inputDeviceName;
        mData.appData.audioSettings.outputDevice = setup.outputDeviceName;

        AudioManager::getInstance().setBufferSize(bufferSize);

        mInfoPanel->setSampleRate(sampleRate);
        mInfoPanel->setBufferSize(bufferSize);
        mInfoPanel->setNumInputs(inputCount);
        mInfoPanel->setNumOutputs(outputCount);

        output_patch_t const maxOutputPatch{ outputCount };

        // reset stereo routing if current output channels don't exist
        if (mData.appData.stereoRouting.left.get() > maxOutputPatch.get()
            || mData.appData.stereoRouting.right.get() > maxOutputPatch.get()) {
            StereoRouting const newStereoRouting;
            setStereoRouting(newStereoRouting);
        }

        mControlPanel->updateMaxOutputPatch(maxOutputPatch, mData.appData.stereoRouting);
    }

    refreshSpeakers();
}

//==============================================================================
juce::PopupMenu MainContentComponent::getMenuForIndex(int /*menuIndex*/, const juce::String & menuName)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    juce::ApplicationCommandManager * commandManager = &mMainWindow.getApplicationCommandManager();

    auto const extractTemplatesToMenu = [&](auto const & templates) {
        juce::PopupMenu menu{};
        for (auto const & setupTemplate : templates) {
            menu.addCommandItem(commandManager, setupTemplate.commandId, setupTemplate.name);
        }
        return menu;
    };

    auto const extractTemplatesToMenuAndSubMenu = [&](auto const & templates, auto const & surroundTemplates) {
        juce::PopupMenu menu{};
        menu.addSubMenu("Surround layouts ITU", extractTemplatesToMenu(surroundTemplates));

        for (auto const & setupTemplate : templates) {
            menu.addCommandItem(commandManager, setupTemplate.commandId, setupTemplate.name);
        }
        return menu;
    };

    auto const getProjectTemplatesMenu = [&]() {
        juce::PopupMenu menu{};
        menu.addSubMenu("Dome", extractTemplatesToMenu(PROJECT_TEMPLATES.dome));
        menu.addSubMenu("Cube", extractTemplatesToMenu(PROJECT_TEMPLATES.cube));
        menu.addSubMenu("Hybrid", extractTemplatesToMenu(PROJECT_TEMPLATES.hybrid));
        return menu;
    };

    auto const getSpeakerSetupTemplatesMenu = [&]() {
        juce::PopupMenu menu{};
        menu.addSubMenu(
            "Dome",
            extractTemplatesToMenuAndSubMenu(SPEAKER_SETUP_TEMPLATES.dome, SPEAKER_SETUP_TEMPLATES.domeSurround));
        menu.addSubMenu("Cube", extractTemplatesToMenu(SPEAKER_SETUP_TEMPLATES.cube));
        return menu;
    };

    juce::PopupMenu menu;

    if (menuName == "File") {
        menu.addCommandItem(commandManager, CommandId::newProjectId);
        menu.addCommandItem(commandManager, CommandId::openProjectId);
        menu.addSubMenu("Project Templates", getProjectTemplatesMenu());
        menu.addCommandItem(commandManager, CommandId::saveProjectId);
        menu.addCommandItem(commandManager, CommandId::saveProjectAsId);
        menu.addSeparator();
        menu.addCommandItem(commandManager, CommandId::openSpeakerSetupId);
        menu.addSubMenu("Speaker Setup Templates", getSpeakerSetupTemplatesMenu());
        menu.addCommandItem(commandManager, CommandId::saveSpeakerSetupId);
        menu.addCommandItem(commandManager, CommandId::saveSpeakerSetupAsId);
        menu.addSeparator();
        menu.addCommandItem(commandManager, CommandId::openSofaFileId);
        menu.addCommandItem(commandManager, CommandId::setUseDefaultBinauralProfile);
        menu.addSeparator();
        menu.addCommandItem(commandManager, CommandId::openSettingsWindowId);
#if !JUCE_MAC
        menu.addSeparator();
        menu.addCommandItem(commandManager, CommandId::quitId);
#endif
    } else if (menuName == "View") {
        menu.addCommandItem(commandManager, CommandId::show2DViewId);
        menu.addCommandItem(commandManager, CommandId::showSpeakerEditId);
        menu.addCommandItem(commandManager, CommandId::showPlayerWindowId);
        menu.addCommandItem(commandManager, CommandId::showOscMonitorId);
        menu.addCommandItem(commandManager, CommandId::showSpeakerViewId);
        menu.addSeparator();
        menu.addCommandItem(commandManager, CommandId::keepSpeakerViewOnTopId);
        menu.addSeparator();
        menu.addCommandItem(commandManager, CommandId::showHallId);
        menu.addCommandItem(commandManager, CommandId::showSourceNumbersId);
        menu.addCommandItem(commandManager, CommandId::showSpeakerNumbersId);
        menu.addCommandItem(commandManager, CommandId::showSpeakersId);
        if (mAudioProcessor->getSpatAlgorithm()->hasTriplets()) {
            menu.addCommandItem(commandManager, CommandId::showTripletsId);
        } else {
            menu.addItem(CommandId::showTripletsId, "Show Speaker Triplets", false, false);
        }
        menu.addCommandItem(commandManager, CommandId::showSourceActivityId);
        menu.addCommandItem(commandManager, CommandId::showSpeakerActivityId);
        menu.addCommandItem(commandManager, CommandId::showSphereId);
        menu.addSeparator();
        menu.addCommandItem(commandManager, CommandId::colorizeInputsId);
        menu.addCommandItem(commandManager, CommandId::resetInputPosId);
        menu.addCommandItem(commandManager, CommandId::resetMeterClipping);
        menu.addCommandItem(commandManager, CommandId::muteAllSpeakers);
    } else if (menuName == "Help") {
        menu.addCommandItem(commandManager, CommandId::aboutId);
        menu.addCommandItem(commandManager, CommandId::openManualENId);
        menu.addCommandItem(commandManager, CommandId::openManualFRId);
    }
    return menu;
}

//==============================================================================
void MainContentComponent::menuItemSelected(int /*menuItemID*/, int /*topLevelMenuIndex*/)
{
    JUCE_ASSERT_MESSAGE_THREAD;
}

//==============================================================================
// Exit functions.
bool MainContentComponent::isProjectModified() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto const savedElement{ juce::XmlDocument{ juce::File{ mData.appData.lastProject } }.getDocumentElement() };
    jassert(savedElement);
    if (!savedElement) {
        return true;
    }
    auto const savedProject{ ProjectData::fromXml(*savedElement) };
    jassert(savedProject);
    if (!savedProject) {
        return true;
    }

    return mData.project != *savedProject;
}

//==============================================================================
bool MainContentComponent::isSpeakerSetupModified() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto const savedElement{ juce::XmlDocument{ juce::File{ mData.appData.lastSpeakerSetup } }.getDocumentElement() };
    jassert(savedElement);
    if (!savedElement) {
        return true;
    }

    auto const savedSpeakerSetup{ SpeakerSetup::fromXml(*savedElement) };
    jassert(savedSpeakerSetup);
    if (!savedSpeakerSetup) {
        return true;
    }

    return mData.speakerSetup != *savedSpeakerSetup;
}

//==============================================================================
bool MainContentComponent::exitApp()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    static constexpr auto EXIT_APP = true;
    static constexpr auto DONT_EXIT_APP = false;

    if (!makeSureSpeakerSetupIsSavedToDisk()) {
        return DONT_EXIT_APP;
    }

    if (!makeSureProjectIsSavedToDisk()) {
        return DONT_EXIT_APP;
    }

    return EXIT_APP;
}

//==============================================================================
void MainContentComponent::updatePeaks()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto & viewPortData{ mSpeakerViewComponent->getData() };
    auto * flatViewViewportDataQueues{ mFlatViewWindow ? &mFlatViewWindow->getSourceDataQueues() : nullptr };

    auto & audioData{ mAudioProcessor->getAudioData() };
    auto *& sourcePeaksTicket{ mData.mostRecentSourcePeaks };
    audioData.sourcePeaksUpdater.getMostRecent(sourcePeaksTicket);
    if (!sourcePeaksTicket) {
        return;
    }
    auto const & sourcePeaks{ sourcePeaksTicket->get() };
    for (auto const sourceData : mData.project.sources) {
        auto const & peak{ sourcePeaks[sourceData.key] };
        auto const dbPeak{ dbfs_t::fromGain(peak) };
        mSourceSliceComponents[sourceData.key].setLevel(dbPeak);

        if (!sourceData.value->position) {
            continue;
        }

        auto const data{ sourceData.value->toViewportData(
            mData.appData.viewSettings.showSourceActivity ? gainToSourceAlpha(sourceData.key, peak) : 0.8f) };

        // update 3d view
        if (!viewPortData.hotSourcesDataUpdaters.contains(sourceData.key)) {
            viewPortData.hotSourcesDataUpdaters.add(sourceData.key);
        }

        {
            auto & exchanger{ viewPortData.hotSourcesDataUpdaters[sourceData.key] };
            auto * ticket{ exchanger.acquire() };
            ticket->get() = data;
            exchanger.setMostRecent(ticket);
        }

        // update 2d view
        if (flatViewViewportDataQueues) {
            auto & exchanger{ (*flatViewViewportDataQueues)[sourceData.key] };
            auto * ticket{ exchanger.acquire() };
            ticket->get() = data;
            exchanger.setMostRecent(ticket);
        }
    }

    if (mData.appData.stereoMode) {
        auto *& stereoPeaksTicket{ mData.mostRecentStereoPeaks };
        audioData.stereoPeaksUpdater.getMostRecent(stereoPeaksTicket);
        if (stereoPeaksTicket == nullptr) {
            return;
        }

        auto const & stereoPeaks{ stereoPeaksTicket->get() };
        for (size_t i{}; i < 2; ++i) {
            auto const & peak{ stereoPeaks[i] };
            auto const dbPeak{ dbfs_t::fromGain(peak) };
            mStereoSliceComponents[static_cast<int>(i)]->setLevel(dbPeak);
        }
        if (mData.appData.viewSettings.showSpeakerLevels) {
            auto *& speakerPeaksTicket{ mData.mostRecentSpeakerPeaks };
            audioData.speakerPeaksUpdater.getMostRecent(speakerPeaksTicket);
            if (speakerPeaksTicket == nullptr) {
                return;
            }
            auto const & speakerPeaks{ speakerPeaksTicket->get() };
            for (auto const speaker : mData.speakerSetup.speakers) {
                auto const & peak{ speakerPeaks[speaker.key] };
                auto & exchanger{ viewPortData.hotSpeakersAlphaUpdaters[speaker.key] };
                auto * ticket{ exchanger.acquire() };
                ticket->get() = gainToSpeakerAlpha(peak);
                exchanger.setMostRecent(ticket);
            }
        }
        return;
    }

    auto *& speakerPeaksTicket{ mData.mostRecentSpeakerPeaks };
    audioData.speakerPeaksUpdater.getMostRecent(speakerPeaksTicket);
    if (speakerPeaksTicket == nullptr) {
        return;
    }
    auto const & speakerPeaks{ speakerPeaksTicket->get() };
    for (auto const speaker : mData.speakerSetup.speakers) {
        auto const & peak{ speakerPeaks[speaker.key] };
        auto const dbPeak{ dbfs_t::fromGain(peak) };

        if (mSpeakerSliceComponents.contains(speaker.key)) {
            mSpeakerSliceComponents[speaker.key].setLevel(dbPeak);

            auto & exchanger{ viewPortData.hotSpeakersAlphaUpdaters[speaker.key] };
            auto * ticket{ exchanger.acquire() };
            ticket->get() = gainToSpeakerAlpha(peak);
            exchanger.setMostRecent(ticket);
        }
    }
}

//==============================================================================
void MainContentComponent::refreshSourceSlices()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    mSourcesInnerLayout->clearSections();
    mSourceSliceComponents.clear();

    auto const isAtLeastOneSourceSolo{ std::any_of(
        mData.project.sources.cbegin(),
        mData.project.sources.cend(),
        [](SourcesData::ConstNode const & node) { return node.value->state == SliceState::solo; }) };

    auto const directOutChoices{ std::make_shared<DirectOutSelectorComponent::Choices>() };

    auto addSourceSlice = [&](auto const & source, bool visible) {
        auto newSlice = std::make_unique<SourceSliceComponent>(source.key,
                                                               source.value->directOut,
                                                               mData.project.spatMode,
                                                               source.value->hybridSpatMode,
                                                               source.value->colour,
                                                               directOutChoices,
                                                               *this,
                                                               mLookAndFeel,
                                                               mSmallLookAndFeel);

        newSlice->setState(source.value->state, isAtLeastOneSourceSolo);

        auto & addedSlice = mSourceSliceComponents.add(source.key, std::move(newSlice));
        if (!visible)
            addedSlice.setSliceVisible(false);

        mSourcesInnerLayout->addSection(&addedSlice).withChildMinSize();
    };

    for (const auto speaker : mData.speakerSetup.speakers) {
        auto & destination{ speaker.value->isDirectOutOnly ? directOutChoices->directOutputPatches
                                                           : directOutChoices->nonDirectOutputPatches };
        destination.add(speaker.key);
    }

    if (mData.appData.playerExists && mData.appData.playerMode == PlayerMode::ambisonic) {
        for (int i{}; i < mData.appData.playerAmbisonicDirectOutSources.size(); ++i) {
            auto source{ mData.project.sources.getConstNode(mData.appData.playerAmbisonicDirectOutSources[i]) };
            addSourceSlice(source, true);
        }
        for (const auto & source : mData.project.sources) {
            const bool notPresent
                = std::none_of(mData.appData.playerAmbisonicDirectOutSources.begin(),
                               mData.appData.playerAmbisonicDirectOutSources.end(),
                               [&source](const auto & directOutSrc) { return directOutSrc == source.key; });
            if (notPresent) {
                addSourceSlice(source, false);
            }
        }
    } else {
        for (auto const & source : mData.project.sources)
            addSourceSlice(source, true);
    }

    mSourcesInnerLayout->resized();
}

//==============================================================================
void MainContentComponent::refreshSpeakerSlices()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    mSpeakersLayout->clearSections();
    mSpeakerSliceComponents.clear();
    mStereoSliceComponents.clearQuick(true);

    auto const isAtLeastOneSpeakerSolo{ std::any_of(
        mData.speakerSetup.speakers.cbegin(),
        mData.speakerSetup.speakers.cend(),
        [](SpeakersData::ConstNode const & node) { return node.value->state == SliceState::solo; }) };

    if (mData.appData.stereoMode) {
        auto const slicesState{ mData.speakerSetup.generalMute ? SliceState::muted : SliceState::normal };
        auto newLeftSlice{ std::make_unique<StereoSliceComponent>("L", mLookAndFeel, mSmallLookAndFeel) };
        auto newRightSlice{ std::make_unique<StereoSliceComponent>("R", mLookAndFeel, mSmallLookAndFeel) };
        newLeftSlice->setState(slicesState, false);
        newRightSlice->setState(slicesState, false);
        mSpeakersLayout->addSection(mStereoSliceComponents.add(std::move(newLeftSlice))).withChildMinSize();
        mSpeakersLayout->addSection(mStereoSliceComponents.add(std::move(newRightSlice))).withChildMinSize();
    } else {
        for (auto const outputPatch : mData.speakerSetup.ordering) {
            auto newSlice{
                std::make_unique<SpeakerSliceComponent>(outputPatch, *this, mLookAndFeel, mSmallLookAndFeel)
            };
            auto const & speaker{ mData.speakerSetup.speakers[outputPatch] };
            newSlice->setState(speaker.state, isAtLeastOneSpeakerSolo);
            newSlice->setSpeakerColour(speaker.colour);
            auto & addedSlice{ mSpeakerSliceComponents.add(outputPatch, std::move(newSlice)) };
            mSpeakersLayout->addSection(&addedSlice).withChildMinSize();
        }
    }

    mSpeakersLayout->resized();
}

//==============================================================================
void MainContentComponent::refreshSpeakersTitle()
{
    auto speakerSetupName{ juce::File{ mData.appData.lastSpeakerSetup }.getFileNameWithoutExtension() };
    speakerSetupName = speakerSetupName == "" ? "" : juce::String(" - " + speakerSetupName);
    mSpeakersSection->setTitle("Speakers" + speakerSetupName);
    mSpeakersSection->repaint();
}

//==============================================================================
void MainContentComponent::updateSourceSpatData(source_index_t const sourceIndex)
{
    jassert(!isProbablyAudioThread());

    juce::ScopedReadLock const lock{ mLock };
    mAudioProcessor->getSpatAlgorithm()->updateSpatData(sourceIndex, mData.project.sources[sourceIndex]);
}

//==============================================================================
void MainContentComponent::setLegacySourcePosition(source_index_t const sourceIndex,
                                                   radians_t const azimuth,
                                                   radians_t const elevation,
                                                   float const length,
                                                   float const newAzimuthSpan,
                                                   float const newZenithSpan)
{
    ASSERT_OSC_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (!mData.project.sources.contains(sourceIndex)) {
        // There used to be an assert here, but by design we want to allow SpatGRIS to have more or less sources than
        // ControlGRIS, to allow N number of ControlGRIS/controller instances to connect to M number of
        // SpatGRIS/spatializer instances.
        return;
    }

    auto const getCorrectedPosition = [&]() -> Position {
        auto const & projectSpatMode{ mData.project.spatMode };
        auto const spatMode{ projectSpatMode == SpatMode::hybrid ? mData.project.sources[sourceIndex].hybridSpatMode
                                                                 : projectSpatMode };

        switch (spatMode) {
        case SpatMode::vbap:
            return Position{ PolarVector{ azimuth, elevation, 1.0f } };

        case SpatMode::mbap:
            return LegacyLbapPosition{ azimuth, elevation, length }.toPosition();
        case SpatMode::hybrid:
        case SpatMode::invalid:
            break;
        }
        jassertfalse;
        return {};
    };

    auto const correctedPosition{ getCorrectedPosition() };
    auto & source{ mData.project.sources[sourceIndex] };

    if (correctedPosition == source.position && juce::approximatelyEqual(newAzimuthSpan, source.azimuthSpan)
        && juce::approximatelyEqual(newZenithSpan, source.zenithSpan)) {
        return;
    }

    juce::ScopedWriteLock const writeLock{ mLock };

    source.position = correctedPosition;
    source.azimuthSpan = newAzimuthSpan;
    source.zenithSpan = newZenithSpan;

    updateSourceSpatData(sourceIndex);
}

//==============================================================================
void MainContentComponent::setSourcePosition(source_index_t const sourceIndex,
                                             Position position,
                                             float azimuthSpan,
                                             float zenithSpan)
{
    ASSERT_OSC_THREAD;

    juce::ScopedWriteLock const lock{ getLock() };

    if (!mData.project.sources.contains(sourceIndex)) {
        // There used to be an assert here, but by design we want to allow SpatGRIS to have more or less sources than
        // ControlGRIS, to allow N number of ControlGRIS/controller instances to connect to M number of
        // SpatGRIS/spatializer instances.
        return;
    }

    auto & source{ mData.project.sources[sourceIndex] };

    azimuthSpan = std::clamp(azimuthSpan, 0.0f, 1.0f);
    zenithSpan = std::clamp(zenithSpan, 0.0f, 1.0f);

    auto const & projectSpatMode{ mData.project.spatMode };
    auto const effectiveSpatMode{ projectSpatMode == SpatMode::hybrid ? source.hybridSpatMode : projectSpatMode };
    switch (effectiveSpatMode) {
    case SpatMode::vbap:
        position = position.getPolar().normalized();
        break;
    case SpatMode::mbap:
        position = position.getCartesian().clampedToFarField();
        break;
    case SpatMode::hybrid:
    case SpatMode::invalid:
        jassertfalse;
        break;
    }

    if (position == source.position && juce::approximatelyEqual(azimuthSpan, source.azimuthSpan)
        && juce::approximatelyEqual(zenithSpan, source.zenithSpan)) {
        return;
    }

    source.position = position;
    source.azimuthSpan = azimuthSpan;
    source.zenithSpan = zenithSpan;

    updateSourceSpatData(sourceIndex);
}

//==============================================================================
void MainContentComponent::resetSourcePosition(source_index_t const sourceIndex)
{
    juce::ScopedWriteLock const lock{ mLock };

    if (!mData.project.sources.contains(sourceIndex)) {
        // There used to be an assert here, but by design we want to allow SpatGRIS to have more or less sources than
        // ControlGRIS, to allow N number of ControlGRIS/controller instances to connect to M number of
        // SpatGRIS/spatializer instances.
        return;
    }

    mData.project.sources[sourceIndex].position = tl::nullopt;
    updateSourceSpatData(sourceIndex);

    // Called from the OSC thread: the views are fed and owned by the message thread.
    juce::MessageManager::callAsync([this, sourceIndex] {
        juce::ScopedWriteLock const asyncLock{ mLock };
        // Don't hide a source that received a new position in the meantime.
        if (mData.project.sources.contains(sourceIndex) && !mData.project.sources[sourceIndex].position) {
            clearSourceViewportData(sourceIndex);
        }
    });
}

//==============================================================================
void MainContentComponent::projectSourceIndexChanged(source_index_t oldSourceIndex, source_index_t newSourceIndex)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & sources{ mData.project.sources };
    sources.add(newSourceIndex, std::make_unique<SourceData>(sources[oldSourceIndex]));
    sources.remove(oldSourceIndex);

    auto & order{ mData.project.ordering };
    order.set(order.indexOf(oldSourceIndex), newSourceIndex);

    mData.project.ordering.sort();

    refreshSourceSlices();
    refreshSpeakerSlices();
}

//==============================================================================
void MainContentComponent::speakerDirectOutOnlyChanged(output_patch_t const outputPatch, bool const state)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & speaker{ mData.speakerSetup.speakers[outputPatch] };
    auto & val{ speaker.isDirectOutOnly };
    if (state != val) {
        val = state;

        if (!state && mData.speakerSetup.spatMode != SpatMode::mbap) {
            speaker.position = speaker.position.normalized();
        }

        refreshAudioProcessor();
        refreshViewportConfig();
        refreshSourceSlices();
    }
}

//==============================================================================
void MainContentComponent::speakerOutputPatchChanged(output_patch_t const oldOutputPatch,
                                                     output_patch_t const newOutputPatch)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & speakers{ mData.speakerSetup.speakers };
    speakers.add(newOutputPatch, std::make_unique<SpeakerData>(speakers[oldOutputPatch]));
    speakers.remove(oldOutputPatch);

    auto & order{ mData.speakerSetup.ordering };
    order.set(order.indexOf(oldOutputPatch), newOutputPatch);

    refreshSourceSlices();
    refreshSpeakerSlices();
}

std::map<output_patch_t, tl::optional<Position>> MainContentComponent::getSpeakersGroupCenters()
{
    std::map<output_patch_t, tl::optional<Position>> speaker_group_center{};
    // the first child is the main speaker group where individual speakers and speaker groups are stored.
    auto main_speaker_group = mData.speakerSetup.speakerSetupValueTree.getChild(0);
    for (int i = 0; i < main_speaker_group.getNumChildren(); i++) {
        auto node = main_speaker_group.getChild(i);
        // if the node is a speakergroup, search all the group for a child
        // that has the right id and return the Position of the group.
        if (node.getType() == SPEAKER_GROUP) {
            auto sub_group = node;
            Position center_position = juce::VariantConverter<Position>::fromVar(sub_group[CARTESIAN_POSITION]);
            for (int j = 0; j < sub_group.getNumChildren(); j++) {
                auto speaker = sub_group.getChild(j);
                auto const speaker_patch_id = output_patch_t{ speaker[SPEAKER_PATCH_ID] };
                speaker_group_center[speaker_patch_id] = center_position;
            }
            // if the node is not a group it's a speaker and we don't care. If its id matches, return its position.
        } else {
            auto const speaker_patch_id = output_patch_t{ node[SPEAKER_PATCH_ID] };
            speaker_group_center[speaker_patch_id] = tl::nullopt;
        }
    }
    return speaker_group_center;
}

//==============================================================================
void MainContentComponent::setSpeakerGain(output_patch_t const outputPatch, dbfs_t const gain)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.speakerSetup.speakers[outputPatch].gain = gain;

    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::setSpeakerHighPassFreq(output_patch_t const outputPatch, hz_t const freq)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (!mData.speakerSetup.speakers.contains(outputPatch)) {
        jassertfalse;
        return;
    }

    auto & speaker{ mData.speakerSetup.speakers[outputPatch] };

    if (freq == hz_t{ 0.0f }) {
        speaker.highpassData.reset();
    } else {
        speaker.highpassData = SpeakerHighpassData{ freq };
    }
    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::setOscPort(int const newOscPort)
{
    juce::ScopedWriteLock const lock{ mLock };
    const auto oldPort = mData.appData.networkSettings.oscPort;
    mData.appData.networkSettings.oscPort = newOscPort;
    if (!mOscInput) {
        return;
    }
    mOscInput->closeConnection();
    const bool success = mOscInput->startConnection(newOscPort);
    // rollback if it didn't work
    if (!success) {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::AlertIconType::InfoIcon,
                                               "Could not change OSC input port",
                                               "Could not change the OSC input port to " + juce::String(newOscPort)
                                                   + " . Some other application may have the same port open ?\n",
                                               "Ok",

                                               this);

        mData.appData.networkSettings.oscPort = oldPort;
        // we don't check if this one works, lets hope it does.
        mOscInput->startConnection(oldPort);
    }
}

void MainContentComponent::setStandaloneSpeakerViewInputPort(tl::optional<int> port)
{
    mData.appData.networkSettings.standaloneSpeakerViewInputPort = port;
}

void MainContentComponent::setStandaloneSpeakerViewOutput(tl::optional<int> port, tl::optional<juce::String> address)
{
    mData.appData.networkSettings.standaloneSpeakerViewOutputPort = port;
    mData.appData.networkSettings.standaloneSpeakerViewOutputAddress = address;
}

int MainContentComponent::getOscPort() const
{
    return mData.appData.networkSettings.oscPort;
}

//==============================================================================
void MainContentComponent::setSpeakerSetupDiffusion(float diffusion)
{
    mData.speakerSetup.diffusion = diffusion;
    mData.speakerSetup.speakerSetupValueTree.setProperty(DIFFUSION, diffusion, nullptr);
}

//==============================================================================
void MainContentComponent::setPinkNoiseGain(tl::optional<dbfs_t> const gain)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (gain == mData.pinkNoiseLevel) {
        return;
    }

    mData.pinkNoiseLevel = gain;
    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::setPinkNoiseType(bool isPulsed)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.pinkNoisePulsed = isPulsed;
    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::setSourceColor(source_index_t const sourceIndex, juce::Colour const colour)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (sourceIndex > getMaxProjectSourceIndex() || !mData.project.sources.contains(sourceIndex)) {
        return;
    }

    juce::ScopedWriteLock const lock{ mLock };

    mData.project.sources[sourceIndex].colour = colour;
    mSourceSliceComponents[sourceIndex].setSourceColour(colour);
}

//==============================================================================
void MainContentComponent::setSourceState(source_index_t const sourceIndex, SliceState const state)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.project.sources[sourceIndex].state = state;

    refreshAudioProcessor();
    refreshSourceSlices();
}

//==============================================================================
void MainContentComponent::setSelectedSpeakers(juce::Array<output_patch_t> const selection)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (mEditSpeakersWindow) {
        output_patch_t const unusedOutputPatchFromSV{ 0 };
        if (selection.contains(unusedOutputPatchFromSV))
            return;
    }

    for (auto const speaker : mData.speakerSetup.speakers) {
        auto const isSelected{ selection.contains(speaker.key) };

        if (speaker.value->isSelected == isSelected) {
            if (speaker.value->isSelected && !mEditSpeakersWindow) {
                speaker.value->isSelected = false;
                mSpeakerSliceComponents[speaker.key].setSelected(false);
            }
            continue;
        }

        speaker.value->isSelected = isSelected;
        if (mSpeakerSliceComponents.contains(speaker.key)) {
            mSpeakerSliceComponents[speaker.key].setSelected(isSelected);
        }

        if (!isSelected || !mEditSpeakersWindow) {
            continue;
        }

        mEditSpeakersWindow->selectSpeaker(speaker.key);
    }

    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::setSpeakerColor(output_patch_t const outputPatch, tl::optional<juce::Colour> const colour)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    {
        juce::ScopedWriteLock const lock{ mLock };

        if (!mData.speakerSetup.speakers.contains(outputPatch)) {
            return;
        }

        mData.speakerSetup.speakers[outputPatch].colour = colour;
        updateSpeakerSetupValueTree();

        if (mSpeakerSliceComponents.contains(outputPatch)) {
            mSpeakerSliceComponents[outputPatch].setSpeakerColour(colour);
        }
    }

    refreshViewportConfig();
}

//==============================================================================
tl::optional<output_patch_t> MainContentComponent::getNextSpeakerOutputPatch(output_patch_t const outputPatch) const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto const & ordering{ mData.speakerSetup.ordering };
    auto const index{ ordering.indexOf(outputPatch) };
    if (index < 0 || index + 1 >= ordering.size()) {
        return tl::nullopt;
    }

    return ordering[index + 1];
}

//==============================================================================
void MainContentComponent::setSpeakerState(output_patch_t const outputPatch, SliceState const state)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.speakerSetup.speakers[outputPatch].state = state;
    updateSpeakerSetupValueTree();

    refreshAudioProcessor();
    refreshSpeakerSlices();
}

//==============================================================================
void MainContentComponent::setSourceDirectOut(source_index_t const sourceIndex,
                                              tl::optional<output_patch_t> const outputPatch)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.project.sources[sourceIndex].directOut = outputPatch;

    if (mData.appData.stereoMode) {
        refreshSpeakers();
    } else {
        refreshAudioProcessor();
    }

    mSourceSliceComponents[sourceIndex].setDirectOut(outputPatch);
}

//==============================================================================
void MainContentComponent::refreshAudioProcessor() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    if (!mAudioProcessor) {
        return;
    }

    mAudioProcessor->setAudioConfig(mData.toAudioConfig());
}

//==============================================================================
void MainContentComponent::refreshSpatAlgorithm()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    if (!mAudioProcessor) {
        return;
    }

    juce::ScopedLock const audioLock{ mAudioProcessor->getLock() };

    auto & oldSpatAlgorithm{ mAudioProcessor->getSpatAlgorithm() };

    mIsRefreshingSpatAlgorithm = true;

    // AbstractSpatAlgorithm::make can make a hybrid mode algorithm with multicore dsp
    // enable but this has been benchmarked to be less performant than single core.
    const bool shouldUseMulticoreDSP = mData.project.useMulticoreDSP && mData.project.spatMode != SpatMode::hybrid;

    // necessary to have the right preset at project initialization.
    SpinSleepWait::setPerformancePreset(mData.project.multicoreDSPPreset);

    auto newSpatAlgorithm{ AbstractSpatAlgorithm::make(mData.speakerSetup,
                                                       mData.project.spatMode,
                                                       mData.appData.stereoMode,
                                                       mData.project.sources,
                                                       mData.appData.audioSettings.sampleRate,
                                                       mData.appData.audioSettings.bufferSize,
                                                       mData.appData.binauralSettings,
                                                       shouldUseMulticoreDSP) };

    if (mData.appData.stereoMode == StereoMode::hrtf) {
        mIsProcessingBinauralSofaFile = true;
        newSpatAlgorithm->setCallback([this](int state) { setBinauralReadyToProcess(state); });
    }

    if (newSpatAlgorithm->getError()
        && (!oldSpatAlgorithm || oldSpatAlgorithm->getError() != newSpatAlgorithm->getError())) {
        switch (*newSpatAlgorithm->getError()) {
        case AbstractSpatAlgorithm::Error::notEnoughDomeSpeakers:
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::AlertIconType::InfoIcon,
                                                   "Disabled spatialization",
                                                   "Domes need at least 3 speakers.\n",
                                                   "Ok",
                                                   this);
            break;
        case AbstractSpatAlgorithm::Error::notEnoughCubeSpeakers:
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::AlertIconType::InfoIcon,
                                                   "Disabled spatialization",
                                                   "Cube spatialization requires at least 2 spatialized speakers.\n",
                                                   "Ok",
                                                   this);
            break;
        case AbstractSpatAlgorithm::Error::flatDomeSpeakersTooFarApart:
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::AlertIconType::InfoIcon,
                                                   "Disabled spatialization",
                                                   "If all speakers are at the same height, Domes require their "
                                                   "speakers not to be more than 170 degrees apart from each others.\n",
                                                   "Ok",
                                                   this);
            break;
        case AbstractSpatAlgorithm::Error::failedToSpawnThreadpool:
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::AlertIconType::InfoIcon,
                                                   "Disabled spatialization",
                                                   "Failed to create threadpool.",
                                                   "Ok",
                                                   this);
            break;
        default:
            jassertfalse;
            break;
        }
    }

    oldSpatAlgorithm = std::move(newSpatAlgorithm);
    mIsRefreshingSpatAlgorithm = false;

    refreshAudioProcessor();
    reassignSourcesPositions();
}

//==============================================================================
void MainContentComponent::refreshViewportConfig() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    if (!mAudioProcessor) {
        return;
    }
    auto const & spatAlgorithm{ *mAudioProcessor->getSpatAlgorithm() };

    auto const newConfig{ mData.toViewportConfig() };
    if (newConfig.viewSettings.showSpeakerTriplets && spatAlgorithm.hasTriplets()) {
        mSpeakerViewComponent->setTriplets(spatAlgorithm.getTriplets());
    }
    mSpeakerViewComponent->setConfig(newConfig, mData.project.sources);
}

//==============================================================================
void MainContentComponent::setShowTriplets(bool const state)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    mData.appData.viewSettings.showSpeakerTriplets = state;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::setSourceHybridSpatMode(source_index_t const sourceIndex, SpatMode const spatMode)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & sources{ mData.project.sources };

    if (!sources.contains(sourceIndex)) {
        jassertfalse;
        return;
    }

    auto & source{ sources[sourceIndex] };

    source.hybridSpatMode = spatMode;

    // we need to erase the position in the current spat algorithm
    auto const position{ source.position };
    source.position = tl::nullopt;
    updateSourceSpatData(sourceIndex);

    // we now reinstate the position and update again
    source.position = position;
    updateSourceSpatData(sourceIndex);

    refreshViewportConfig();
    mSourceSliceComponents[sourceIndex].setHybridSpatMode(spatMode);
}

//==============================================================================
void MainContentComponent::setSourceNewSourceIndex(source_index_t oldSourceIndex, source_index_t newSourceIndex)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (mData.project.sources.contains(newSourceIndex) || mPlayerWindow != nullptr) {
        return;
    }

    projectSourceIndexChanged(oldSourceIndex, newSourceIndex);
    refreshSpatAlgorithm();
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::reorderSpeakers(juce::Array<output_patch_t> && newOrder)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & order{ mData.speakerSetup.ordering };
    jassert(newOrder.size() == order.size());
    order = std::move(newOrder);
}

//==============================================================================
output_patch_t MainContentComponent::getNextSpeakerOutputPatch() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto const & patches{ mData.speakerSetup.ordering };

    // look for the first free patch number
    output_patch_t nextFreePatch{ 1 };
    while (std::find(patches.begin(), patches.end(), nextFreePatch) != patches.end())
        ++nextFreePatch;

    // and return it
    return nextFreePatch;
}

//==============================================================================
int MainContentComponent::getNumSpeakerOutputPatch() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    return mData.speakerSetup.ordering.size();
}

//==============================================================================
void MainContentComponent::updateSpeakerSetupValueTree()
{
    auto const mainGroup{ mData.speakerSetup.speakerSetupValueTree.getChild(0) };
    jassert(mainGroup.getType() == SPEAKER_GROUP);

    auto const syncSpeakerVt = [this](juce::ValueTree speakerVt) {
        if (!speakerVt.hasProperty(IO_STATE)) {
            return;
        }
        const auto id{ output_patch_t(speakerVt[SPEAKER_PATCH_ID]) };
        if (!mData.speakerSetup.speakers.contains(id)) {
            return;
        }
        auto const & speaker{ mData.speakerSetup.speakers[id] };
        speakerVt.setProperty(IO_STATE, sliceStateToString(speaker.state), nullptr);
        if (speaker.colour) {
            speakerVt.setProperty(SPEAKER_COLOUR, speaker.colour->toString(), nullptr);
        } else {
            speakerVt.removeProperty(SPEAKER_COLOUR, nullptr);
        }
    };

    for (auto child : mainGroup) {
        if (child.getType() == SPEAKER_GROUP) {
            for (auto subChild : child) {
                syncSpeakerVt(subChild);
            }
        } else if (child.getType() == SPEAKER) {
            syncSpeakerVt(child);
        } else {
            jassertfalse;
            return;
        }
    }
}

//==============================================================================
tl::optional<SpeakerSetup> MainContentComponent::extractSpeakerSetup(juce::File const & file)
{
    auto const displayError = [&](juce::String const & message) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                               "Unable to open Speaker Setup.",
                                               message,
                                               "OK",
                                               nullptr,
                                               nullptr);
    };

    if (!file.existsAsFile()) {
        displayError("File \"" + file.getFullPathName() + "\" does not exist.");
        return tl::nullopt;
    }

    juce::XmlDocument xmlDoc{ file };
    auto const mainXmlElem(xmlDoc.getDocumentElement());
    if (!mainXmlElem) {
        displayError("Corrupted file.\n" + xmlDoc.getLastParseError());
        return tl::nullopt;
    }

    if (mainXmlElem->hasTagName("ServerGRIS_Preset") || mainXmlElem->hasTagName(ProjectData::XmlTags::MAIN_TAG)) {
        displayError("This is a project file, not a Speaker Setup !");
        return tl::nullopt;
    }

    auto speakerSetup{ SpeakerSetup::fromXml(*mainXmlElem) };

    if (!speakerSetup) {
        auto const version{ SpatGrisVersion::fromString(
            mainXmlElem->getStringAttribute(SpeakerSetup::XmlTags::VERSION)) };
        if (version.compare(SPAT_GRIS_VERSION) > 0) {
            // TODO: Not sure this can be hit since v4...
            displayError("This speaker setup was created using a newer version of SpatGRIS that is not compatible with "
                         "this one.\nPlease upgrade to the latest version.");
        } else {
            displayError("File \"" + file.getFullPathName()
                         + "\" is missing one more mandatory parameters.\nYour file might be corrupted.");
        }
    } else {
        auto ssVersion{ SpatGrisVersion::fromString(
            speakerSetup->speakerSetupValueTree[SPEAKER_SETUP_VERSION].toString()) };
        if (ssVersion.compare(SPAT_GRIS_VERSION) > 0) {
            displayError("This speaker setup was created using a newer version of SpatGRIS that is not compatible with "
                         "this one.\nPlease upgrade to the latest version.");
            speakerSetup = tl::nullopt;
        }
    }

    return speakerSetup;
}

//==============================================================================
source_index_t MainContentComponent::addSource(std::optional<source_index_t> sourceToCopy, std::optional<int> index)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto newSource{ std::make_unique<SourceData>() };

    if (sourceToCopy) {
        auto const sourceToCopyExists{ mData.project.sources.contains(*sourceToCopy) };
        jassert(sourceToCopyExists);
        if (sourceToCopyExists) {
            *newSource = mData.project.sources[*sourceToCopy];
        }
    }

    auto const newSourceIndex{ getFirstAvailableProjectSourceIndex() };

    if (index) {
        auto const isValidIndex{ *index >= 0 && !mData.project.ordering.contains(static_cast<source_index_t>(*index)) };
        if (isValidIndex) {
            mData.project.ordering.insert(*index, newSourceIndex);
        } else {
            static constexpr auto AT_END = -1;
            mData.project.ordering.insert(AT_END, newSourceIndex);
        }
    } else {
        mData.project.ordering.add(newSourceIndex);
    }

    mData.project.sources.add(newSourceIndex, std::move(newSource));

    return newSourceIndex;
}

//==============================================================================
void MainContentComponent::removeSource(source_index_t const sourceIndex)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const dataLock{ mLock };
    juce::ScopedLock const audioLock{ mAudioProcessor->getLock() };

    mData.project.ordering.removeFirstMatchingValue(sourceIndex);
    mData.project.sources.remove(sourceIndex);
}

//==============================================================================
void MainContentComponent::reorderSources(juce::Array<source_index_t> newOrder)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & order{ mData.project.ordering };
    jassert(newOrder.size() == order.size());
    order = std::move(newOrder);
    refreshSourceSlices();
}

//==============================================================================
source_index_t MainContentComponent::getMaxProjectSourceIndex() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto const & indexes{ mData.project.ordering };
    auto const * maxIterator{ std::max_element(indexes.begin(), indexes.end()) };
    auto const maxIndex{ maxIterator != mData.project.ordering.end() ? *maxIterator : source_index_t{} };

    return maxIndex;
}

//==============================================================================
source_index_t MainContentComponent::getFirstAvailableProjectSourceIndex() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    source_index_t firstAvailableIndex{};
    for (source_index_t i{ 1 }; mData.project.ordering.contains(i); ++i) {
        firstAvailableIndex = static_cast<source_index_t>(i.get() + 1);
    }

    return firstAvailableIndex;
}

//==============================================================================
source_index_t MainContentComponent::getNextProjectSourceIndex(source_index_t currentSourceIndex)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto source = mData.project.sources.getNode(currentSourceIndex);
    auto nextSourceIndex = mData.project.sources.getNextUsedKey(source.key);

    return nextSourceIndex;
}

//==============================================================================
output_patch_t MainContentComponent::addSpeaker(tl::optional<output_patch_t> const speakerToCopy,
                                                tl::optional<int> const index)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto newSpeaker{ std::make_unique<SpeakerData>() };

    if (speakerToCopy) {
        auto const speakerToCopyExists{ mData.speakerSetup.speakers.contains(*speakerToCopy) };
        jassert(speakerToCopyExists);
        if (speakerToCopyExists) {
            *newSpeaker = mData.speakerSetup.speakers[*speakerToCopy];
        }
    }

    auto const newOutputPatch{ getNextSpeakerOutputPatch() };

    if (index) {
        auto const actualIndex{ *index };
        auto const isValidIndex{ actualIndex >= 0 && actualIndex < mData.speakerSetup.ordering.size() };
        if (isValidIndex) {
            mData.speakerSetup.ordering.insert(actualIndex, newOutputPatch);
        } else {
            static constexpr auto AT_END = -1;
            mData.speakerSetup.ordering.insert(AT_END, newOutputPatch);
        }
    } else {
        mData.speakerSetup.ordering.add(newOutputPatch);
    }

    mData.speakerSetup.speakers.add(newOutputPatch, std::move(newSpeaker));

    return newOutputPatch;
}

//==============================================================================
void MainContentComponent::addSpeaker(const SpeakerData & speakerData, int index, output_patch_t newOutputPatch)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

#if DEBUG_SPEAKER_EDITION
    DBG("MainContentComponent::addSpeaker() with output patch: "
        << newOutputPatch.toString() << " and index: " << juce::String(index)
        << " and ordering: " << getJuceArrayString(mData.speakerSetup.ordering));
#endif

    if (!mData.speakerSetup.ordering.contains(newOutputPatch)) {
        auto const isValidIndex{ index >= 0 && index < mData.speakerSetup.ordering.size() };
        if (isValidIndex) {
            mData.speakerSetup.ordering.insert(index, newOutputPatch);
        } else {
            static constexpr auto AT_END = -1;
            mData.speakerSetup.ordering.insert(AT_END, newOutputPatch);
        }

        mData.speakerSetup.speakers.add(newOutputPatch, std::make_unique<SpeakerData>(speakerData));
    }

#if DEBUG_SPEAKER_EDITION
    DBG("after MainContentComponent::addSpeaker() we got: " << mData.speakerSetup.speakers.toString()
                                                            << " and ordering: "
                                                            << getJuceArrayString(mData.speakerSetup.ordering));
#endif
}

//==============================================================================
void MainContentComponent::removeSpeaker(output_patch_t const outputPatch, bool shouldRefreshSpeakers /*= true*/)
{
    JUCE_ASSERT_MESSAGE_THREAD;

#if DEBUG_SPEAKER_EDITION
    DBG("removing speaker with output patch: " << outputPatch.toString()
                                               << " and ordering: " << getJuceArrayString(mData.speakerSetup.ordering));
#endif

    juce::ScopedWriteLock const dataLock{ mLock };
    juce::ScopedLock const audioLock{ mAudioProcessor->getLock() };

    mData.speakerSetup.ordering.removeFirstMatchingValue(outputPatch);
    mData.speakerSetup.speakers.remove(outputPatch);

#if DEBUG_SPEAKER_EDITION
    DBG("after removal we got: " << mData.speakerSetup.speakers.toString()
                                 << " and ordering: " << getJuceArrayString(mData.speakerSetup.ordering));
#endif

    if (shouldRefreshSpeakers)
        requestSpeakerRefresh();
}

//==============================================================================
void MainContentComponent::refreshSpeakers()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    if (!mAudioProcessor) {
        return;
    }

    refreshSpatAlgorithm();

    if (!mAudioProcessor->getSpatAlgorithm()->hasTriplets()) {
        mData.appData.viewSettings.showSpeakerTriplets = false;
    }

    refreshSourceSlices();
    refreshSpeakerSlices();
    refreshViewportConfig();
    refreshSpeakersTitle();
    if (mEditSpeakersWindow != nullptr) {
        mEditSpeakersWindow->updateWinContent();
    }
}

//==============================================================================
bool MainContentComponent::loadSpeakerSetup(juce::File const & file, LoadSpeakerSetupOption const option)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    auto speakerSetup{ extractSpeakerSetup(file) };

    if (!speakerSetup) {
        return false;
    }

    if (option == LoadSpeakerSetupOption::disallowDiscardingUnsavedChanges) {
        if (!makeSureSpeakerSetupIsSavedToDisk()) {
            return false;
        }
    }

    if (mPlayerWindow != nullptr) {
        mPlayerWindow->stopAudio();
    }

    juce::ScopedWriteLock const lock{ mLock };

    mIsLoadingSpeakerSetupOrProjectFile = true;

    mData.speakerSetup = std::move(*speakerSetup);
    mData.appData.lastSpeakerSetup = file.getFullPathName();

    auto newSpatMode{ mData.speakerSetup.spatMode };

    if (mData.project.spatMode == SpatMode::hybrid && newSpatMode == SpatMode::vbap) {
        newSpatMode = SpatMode::hybrid;
    }

    if (mData.speakerSetup.generalMute) {
        for (auto & speaker : mData.speakerSetup.speakers) {
            speaker.value->state = SliceState::muted;
        }
    }

    setSpatMode(newSpatMode);
    speakerSetup->speakerSetupValueTree.setProperty(SPAT_MODE, spatModeToString(newSpatMode), nullptr);
    mIsLoadingSpeakerSetupOrProjectFile = false;

    if (mPlayerWindow != nullptr) {
        mPlayerWindow->reloadPlayer();
    }

    return true;
}

//==============================================================================
void MainContentComponent::setTitles() const
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    auto const projectFileName{ juce::File{ mData.appData.lastProject }.getFileNameWithoutExtension() };
    auto const mainWindowTitle{ juce::String{ "SpatGRIS v" }
                                + juce::JUCEApplication::getInstance()->getApplicationVersion() + " - "
                                + projectFileName };
    mMainWindow.DocumentWindow::setName(mainWindowTitle);

    auto const speakerSetupFileName{ juce::File{ mData.appData.lastSpeakerSetup }.getFileNameWithoutExtension() };
    mSpeakersSection->setTitle(juce::String("Speakers - " + speakerSetupFileName));
    if (mEditSpeakersWindow != nullptr) {
        auto const windowName{ juce::String{ "Speaker Setup Edition - " }
                               + spatModeToString(mData.speakerSetup.spatMode) + juce::String(" - ")
                               + speakerSetupFileName };
        mEditSpeakersWindow->setName(windowName);
    }

    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::keepSpeakerSetupChangesCallback(int result)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    // 0 = Cancel, 1 = Yes, 2 = No
    if (result == 0) {
        return;
    }
    mEditSpeakersWindow.reset();

    // save to file if we clicked yes
    if (result == 1) {
        if (!saveSpeakerSetup(mData.appData.lastSpeakerSetup)) {
            return; // Cancelling the Save. Should we revert the changes?
        }
    }
    // In all cases, load from file. If we clicked no, this will reset to the previous state.
    loadSpeakerSetup(mData.appData.lastSpeakerSetup, LoadSpeakerSetupOption::allowDiscardingUnsavedChanges);
    setSpatMode(mData.project.spatMode);
    refreshSpeakers();
}

//==============================================================================
void MainContentComponent::ensureVbapIsDomeLikeCallback(int result)
{
    if (result == 0) {
        applySpatModeChange(SpatMode::mbap);
        return;
    }

    for (auto & node : mData.speakerSetup.speakers) {
        auto & speaker{ *node.value };
        if (speaker.isDirectOutOnly) {
            continue;
        }
        speaker.position = speaker.position.normalized();
    }
    applySpatModeChange(SpatMode::vbap);
}

//==============================================================================
void MainContentComponent::savePlayerProjectCallback(int result, juce::File file)
{
    // 0 = Cancel, 1 = Overwrite
    bool shouldOverwriteProjectFile{ result == 0 ? false : true };

    if (shouldOverwriteProjectFile) {
        applySavePlayerProject(file);
    }
}

//==============================================================================
void MainContentComponent::reassignSourcesPositions()
{
    for (auto const & source : mData.project.sources) {
        if (!source.value->position) {
            continue;
        }
        updateSourceSpatData(source.key);
    }
}

//==============================================================================
void MainContentComponent::setBinauralReadyToProcess(int state)
{
    switch (state) {
    case 0:
        // success loading a sofa file
        mIsProcessingBinauralSofaFile = false;
        mBinauralInfosComponent->showSpinningWheel(false);
        mBinauralInfosComponent->showCheckSign();
        break;
    case 1:
        // failed to load sofa file. Using default
        handleSetUseDefaultBinauralProfile();
        break;
    default:
        return;
    }
}

//==============================================================================
void MainContentComponent::audioDeviceConnectionLostCallback(int res)
{
    switch (res) {
    case 0: // Settings
        handleShowPreferences();
        break;
    case 1: // Cancel
        [[fallthrough]];
    default:
        break;
    }
}

//==============================================================================
void MainContentComponent::startOsc()
{
    mOscInput.reset(new OscInput(*this, mLogBuffer));
    mOscInput->startConnection(mData.appData.networkSettings.oscPort);
}

//==============================================================================
void MainContentComponent::stopOsc()
{
    mOscInput->closeConnection();
    mOscInput.reset();
}

//==============================================================================
void MainContentComponent::handlePlayerPlayStop()
{
    if (mPlayerWindow != nullptr) {
        const juce::KeyPress spaceKey(juce::KeyPress::spaceKey);
        mPlayerWindow->keyPressed(spaceKey);
    }
}

//==============================================================================
int MainContentComponent::getSpeakerViewPIDOnMacOS() const
{
    juce::ChildProcess checkPID;
    juce::StringArray launchCommand;

    launchCommand.add("pgrep");
    launchCommand.add("SpeakerView");

    [[maybe_unused]] auto res{ checkPID.start(launchCommand) };
    auto pid{ checkPID.readAllProcessOutput().getIntValue() };

    return pid ? pid : -1;
}

//==============================================================================
bool MainContentComponent::isSpeakerViewProcessRunning() const
{
    if (juce::SystemStats::getOperatingSystemName().contains("Mac")) {
        auto const speakerViewPID{ getSpeakerViewPIDOnMacOS() };
        if (speakerViewPID > 0) {
            return true;
        }
    }

    return mSpeakerViewProcess.isRunning();
}

//==============================================================================
void MainContentComponent::buttonPressed([[maybe_unused]] SpatButton * button)
{
    jassert(button == &mAddRemoveSourcesButton);
    mAddRemoveSourcesWindow
        = std::make_unique<AddRemoveSourcesWindow>(mData.project.sources.size(), *this, mLookAndFeel);
}

//==============================================================================

void MainContentComponent::handleSaveSpeakerSetup()
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const lock{ mLock };

    saveSpeakerSetup(mData.appData.lastSpeakerSetup);
}

//==============================================================================
bool MainContentComponent::saveProject(tl::optional<juce::File> maybeFile)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    static auto const IS_SAVABLE = [](juce::File const & file) { return !file.isAChildOf(CURRENT_WORKING_DIR); };

    if (!maybeFile || !IS_SAVABLE(*maybeFile)) {
        juce::File const lastProjectFile{ mData.appData.lastProject };
        auto const initialFile{ lastProjectFile.isAChildOf(CURRENT_WORKING_DIR)
                                    ? juce::File::getSpecialLocation(
                                          juce::File::SpecialLocationType::userDocumentsDirectory)
                                          .getChildFile(lastProjectFile.getFileName())
                                    : lastProjectFile };
        juce::FileChooser fc{ "Choose file to save to...", initialFile, "*.xml", true, false, this };
        if (!fc.browseForFileToSave(true)) {
            return false;
        }

        maybeFile = fc.getResult();
    }

    auto const file{ *maybeFile };
    auto const content{ mData.project.toXml() };
    auto const success{ content->writeTo(file) };
    jassert(success);

    if (success) {
        mData.appData.lastProject = maybeFile->getFullPathName();
    }

    setTitles();

    return success;
}

//==============================================================================
bool MainContentComponent::saveSpeakerSetup(tl::optional<juce::File> maybeFile)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    static auto const IS_SAVABLE = [](juce::File const & file) { return !file.isAChildOf(CURRENT_WORKING_DIR); };

    if (!maybeFile || !IS_SAVABLE(*maybeFile)) {
        juce::File const & lastSpeakerSetup{ mData.appData.lastSpeakerSetup };
        auto const initialFile{ lastSpeakerSetup.isAChildOf(CURRENT_WORKING_DIR)
                                    ? juce::File::getSpecialLocation(
                                          juce::File::SpecialLocationType::userDocumentsDirectory)
                                          .getChildFile(juce::File{ mData.appData.lastSpeakerSetup }.getFileName())
                                    : lastSpeakerSetup };
        juce::FileChooser fc{ "Choose file to save to...", initialFile, "*.xml", true, false, this };
        if (!fc.browseForFileToSave(true)) {
            return false;
        }

        maybeFile = fc.getResult();
    }

    auto const success = maybeFile->replaceWithText(mData.speakerSetup.speakerSetupValueTree.toXmlString());
    if (success) {
        mData.appData.lastSpeakerSetup = maybeFile->getFullPathName();
        setTitles();
    } else {
        jassertfalse; // could not save the file!
    }

    return success;
}

//==============================================================================
bool MainContentComponent::makeSureProjectIsSavedToDisk() noexcept
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (!isProjectModified()) {
        return true;
    }

    juce::AlertWindow alertWindow{ "Unsaved project",
                                   "Your current project has unsaved changes. Do you wish to save it to disk?",
                                   juce::AlertWindow::AlertIconType::InfoIcon,
                                   this };
    alertWindow.addButton("Save", BUTTON_OK, juce::KeyPress{ juce::KeyPress::returnKey });
    alertWindow.addButton("Discard", BUTTON_DISCARD);
    alertWindow.addButton("Cancel", BUTTON_CANCEL, juce::KeyPress{ juce::KeyPress::escapeKey });

    auto const pressedButton{ alertWindow.runModalLoop() };

    if (mPlayerWindow != nullptr) {
        mPlayerWindow->toFront(true);
    }

    if (pressedButton == BUTTON_CANCEL) {
        return false;
    }

    if (pressedButton == BUTTON_DISCARD) {
        return true;
    }

    jassert(pressedButton == BUTTON_OK);

    return saveProject(tl::nullopt);
}

//==============================================================================
bool MainContentComponent::makeSureSpeakerSetupIsSavedToDisk() noexcept
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (!isSpeakerSetupModified()) {
        return true;
    }

    juce::AlertWindow alertWindow{ "Unsaved speaker setup",
                                   "Your current speaker setup has unsaved changes. Do you wish to save it to disk?",
                                   juce::AlertWindow::AlertIconType::InfoIcon,
                                   this };
    alertWindow.addButton("Save", BUTTON_OK, juce::KeyPress{ juce::KeyPress::returnKey });
    alertWindow.addButton("Discard", BUTTON_DISCARD);
    alertWindow.addButton("Cancel", BUTTON_CANCEL, juce::KeyPress{ juce::KeyPress::escapeKey });

    auto const pressedButton{ alertWindow.runModalLoop() };

    if (pressedButton == BUTTON_CANCEL) {
        return false;
    }

    if (pressedButton == BUTTON_DISCARD) {
        return true;
    }

    jassert(pressedButton == BUTTON_OK);
    return saveSpeakerSetup(tl::nullopt);
}

//==============================================================================
void MainContentComponent::timerCallback()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    // Update levels
    if (!mIsLoadingSpeakerSetupOrProjectFile && !mIsRefreshingSpatAlgorithm) {
        updatePeaks();
    }

    auto & audioManager{ AudioManager::getInstance() };
    auto & audioDeviceManager{ audioManager.getAudioDeviceManager() };
    auto * audioDevice{ audioDeviceManager.getCurrentAudioDevice() };

    if (!audioDevice) {
        return;
    }

    // TODO : static variables no good
    static double cpuRunningAverage{};
    static double amountToRemove{};
    auto const currentCpuUsage{ audioDeviceManager.getCpuUsage() * 100.0 };
    if (currentCpuUsage > cpuRunningAverage) {
        cpuRunningAverage = currentCpuUsage;
        amountToRemove = 0.01;
    } else {
        cpuRunningAverage = std::max(cpuRunningAverage - amountToRemove, currentCpuUsage);
        amountToRemove *= 1.1;
    }

    mInfoPanel->setCpuLoad(cpuRunningAverage);

    // TODO: could this be related to this issue https://github.com/GRIS-UdeM/SpatGRIS/issues/476 ?
    if (mIsProcessForeground != juce::Process::isForegroundProcess()) {
        mIsProcessForeground = juce::Process::isForegroundProcess();
        if (mEditSpeakersWindow != nullptr && mIsProcessForeground) {
            mEditSpeakersWindow->setAlwaysOnTop(true);
        } else if (mEditSpeakersWindow != nullptr && !mIsProcessForeground) {
            mEditSpeakersWindow->setAlwaysOnTop(false);
        }
    }

    if (mData.appData.stereoMode == StereoMode::hrtf) {
        if (mIsProcessingBinauralSofaFile) {
            mBinauralInfosComponent->showSpinningWheel(true);
        }
    }
}

//==============================================================================
void MainContentComponent::paint(juce::Graphics & g)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    g.fillAll(mLookAndFeel.getWinBackgroundColour());
}

//==============================================================================
juce::StringArray MainContentComponent::getMenuBarNames()
{
    JUCE_ASSERT_MESSAGE_THREAD;

    char const * names[] = { "File", "View", "Help", nullptr };
    return juce::StringArray{ names };
}

//==============================================================================
void MainContentComponent::prepareAndStartRecording(juce::File const & fileOrDirectory,
                                                    RecordingOptions const & recordingOptions)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    {
        juce::ScopedWriteLock const lock{ mLock };

        mData.appData.lastRecordingDirectory = fileOrDirectory.getParentDirectory().getFullPathName();
        mData.appData.recordingOptions = recordingOptions;
    }

    juce::ScopedReadLock const lock{ mLock };
    auto const getSpeakersToRecord = [&]() -> juce::Array<output_patch_t> {
        juce::Array<output_patch_t> result{};

        if (mData.appData.stereoMode) {
            // I'm not even sure this is useful
            auto const & routing{ mData.appData.stereoRouting };
            result.add(routing.left);
            result.add(routing.right);
            return result;
        }

        result = mData.speakerSetup.ordering;
        result.sort();

        return result;
    };

    auto const getNumSpeakersDirectOutOnly = [&]() -> int {
        int result{};

        for (auto & spk : mData.speakerSetup.speakers) {
            if (spk.value->isDirectOutOnly) {
                ++result;
            }
        }

        return result;
    };

    auto speakersToRecord = getSpeakersToRecord();
    auto numSpeakersDirectOutOnly = getNumSpeakersDirectOutOnly();

    if (mData.appData.recordingOptions.shouldRecordAmbisonicFiles) {
        auto & ambiEncSpatAlgorithm{ mAudioProcessor->getAmbiEncSpatAlgorithm() };
        auto newAmbiEncSpatAlgorithm{ AmbiEncSpatAlgorithm::make(mData.speakerSetup,
                                                                 mData.project.spatMode,
                                                                 mData.project.sources,
                                                                 mData.appData.audioSettings.sampleRate,
                                                                 mData.appData.audioSettings.bufferSize,
                                                                 mData.appData.binauralSettings) };
        ambiEncSpatAlgorithm = std::move(newAmbiEncSpatAlgorithm);
        static_cast<AmbiEncSpatAlgorithm *>(ambiEncSpatAlgorithm.get())
            ->configure(mData.appData.recordingOptions.ambisonicOrder);
        AudioManager::getInstance().initAmbiEncOutputBuffer(mData.appData.recordingOptions.ambisonicOrder,
                                                            mData.appData.audioSettings.bufferSize,
                                                            numSpeakersDirectOutOnly);
    }

    AudioManager::RecordingParameters const recordingParams{
        fileOrDirectory.getFullPathName(), mData.appData.recordingOptions, mData.appData.audioSettings.sampleRate,
        std::move(speakersToRecord),       mData.appData.lastSpeakerSetup, mData.speakerSetup
    };
    if (AudioManager::getInstance().prepareToRecord(recordingParams)) {
        AudioManager::getInstance().startRecording();

        mControlPanel->setRecordButtonState(RecordButton::State::recording);
        mPrepareToRecordWindow.reset();
    }
}

//==============================================================================
tl::optional<SpeakerSetup> MainContentComponent::playerExtractSpeakerSetup(juce::File const & file)
{
    juce::XmlDocument xmlDoc{ file };
    auto const mainXmlElem{ xmlDoc.getDocumentElement() };

    if (mainXmlElem->hasTagName("SpeakerSetup") || mainXmlElem->hasTagName(SpeakerSetup::XmlTags::MAIN_TAG)) {
        return extractSpeakerSetup(file);
    }

    return tl::nullopt;
}

//==============================================================================
void MainContentComponent::initAndConfigureAmbiDecAlgorithm(int ambisonicChannelCount, int directOutFileCount)
{
    auto & ambiDecSpatAlgorithm{ mAudioProcessor->getAmbiDecSpatAlgorithm() };
    auto newAmbiDecSpatAlgorithm{ AmbiDecSpatAlgorithm::make(mData.speakerSetup,
                                                             mData.project.spatMode,
                                                             mData.project.sources,
                                                             mData.appData.audioSettings.sampleRate,
                                                             mData.appData.audioSettings.bufferSize,
                                                             mData.appData.binauralSettings) };
    ambiDecSpatAlgorithm = std::move(newAmbiDecSpatAlgorithm);
    static_cast<AmbiDecSpatAlgorithm *>(ambiDecSpatAlgorithm.get())
        ->configure(ambisonicChannelCount, directOutFileCount);
    AudioManager::getInstance().initAmbiDecInputBuffer(ambisonicChannelCount,
                                                       mData.appData.audioSettings.bufferSize,
                                                       directOutFileCount);
    static_cast<AmbiDecSpatAlgorithm *>(ambiDecSpatAlgorithm.get())->setCallback([this](int state) {
        if (mPlayerWindow != nullptr) {
            mPlayerWindow->setAmbisonicDecoderReadyToProcess(state);
        }
    });
}

//==============================================================================
void MainContentComponent::handlePlayerSourcesPositions(tl::optional<SpeakerSetup> & playerSpeakerSetup,
                                                        juce::File & playerFilesFolder)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    if (!playerSpeakerSetup) {
        return;
    }

    auto const playerProjectFile{ playerFilesFolder.getFullPathName() + juce::File::getSeparatorString()
                                  + "player_project.xml" };
    const juce::File projectFile{ playerProjectFile };
    if (projectFile.existsAsFile()) {
        loadProject(projectFile, true);
    }

    // instead of numSourcesChanged, remove all sources and rebuild them from the player speaker setup
    if (!projectFile.existsAsFile()) {
        for (auto source : mData.project.sources) {
            removeSource(source.key);
        }

        for (auto const & outputPatch : playerSpeakerSetup->ordering) {
            auto const index{ outputPatch.get() };
            auto newSource{ std::make_unique<SourceData>() };
            auto const newSourceIndex{ static_cast<source_index_t>(outputPatch.get()) };

            mData.project.ordering.insert(index, newSourceIndex);
            mData.project.sources.add(newSourceIndex, std::move(newSource));
        }
    }

    refreshAudioProcessor();
    audioParametersChanged(); // Make sure the size of the buffers does not reset to MAX_NUM_SAMPLES
    refreshSourceSlices();
    handleResetSourcesPositions();

    for (auto & speaker : playerSpeakerSetup->speakers) {
        // update sources data from speakers position of speaker setup
        source_index_t const sourceIndex{ speaker.key.get() };
        auto source = mData.project.sources.getNode(sourceIndex);
        source.value->position = speaker.value->position;
        source.value->azimuthSpan = 0.0f;
        source.value->zenithSpan = 0.0f;

        if (!projectFile.existsAsFile()) {
            // manage source color
            if (speaker.value->isDirectOutOnly) {
                // subs color
                source.value->colour = mLookAndFeel.getSubColor();
                mSourceSliceComponents[source.key].setSourceColour(mLookAndFeel.getSubColor());
            } else {
                source.value->colour = mLookAndFeel.getSourceColor();
                mSourceSliceComponents[source.key].setSourceColour(mLookAndFeel.getSourceColor());
            }
        }

        auto & spatAlgorithm{ *mAudioProcessor->getSpatAlgorithm() };
        spatAlgorithm.updateSpatData(source.key, *source.value);
    }

    if (!projectFile.existsAsFile()) {
        // manage direct outputs speakers
        juce::Array<source_index_t> playerDirectOutSpeakers{};
        juce::Array<output_patch_t> speakerSetupDirectOutSpeakers{};

        for (auto & playerSpeaker : playerSpeakerSetup->speakers) {
            if (playerSpeaker.value->isDirectOutOnly) {
                source_index_t const sourceIndex{ playerSpeaker.key.get() };
                playerDirectOutSpeakers.add(sourceIndex);
            }
        }
        for (auto & speaker : mData.speakerSetup.speakers) {
            if (speaker.value->isDirectOutOnly) {
                speakerSetupDirectOutSpeakers.add(speaker.key);
            }
        }

        if (playerDirectOutSpeakers.size() > 0 && speakerSetupDirectOutSpeakers.size() > 0) {
            int setupIndex{};
            int playerIndex{};
            while (playerIndex < playerDirectOutSpeakers.size()) {
                setSourceDirectOut(playerDirectOutSpeakers[playerIndex], speakerSetupDirectOutSpeakers[setupIndex]);
                setSourceState(playerDirectOutSpeakers[playerIndex], SliceState::normal);
                ++setupIndex;
                ++playerIndex;
                if (setupIndex == speakerSetupDirectOutSpeakers.size()
                    && playerDirectOutSpeakers.size() > speakerSetupDirectOutSpeakers.size()) {
                    setupIndex %= speakerSetupDirectOutSpeakers.size();
                }
            }
        }
    }

    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::handleAmbisonicPlayerSourcesPositions(juce::File & /*playerAmbiconicFilesFolder*/)
{
    JUCE_ASSERT_MESSAGE_THREAD;

    // auto const playerProjectFile{ playerAmbiconicFilesFolder.getFullPathName() + juce::File::getSeparatorString()
    //                               + "ambisonic_player_project.xml" };
    // const juce::File projectFile{ playerProjectFile };
    // if (projectFile.existsAsFile()) {
    //     loadProject(projectFile, true);
    // }

    // Get ambisonic and direct out files count
    auto & ambFilesAudioManager{ AudioManager::getInstance().getAmbiAudioFiles() };
    int ambisonicChannelCount = 0;
    int directFileCount = 0;
    juce::AudioFormatManager audioFormatManager{};

    audioFormatManager.registerBasicFormats();
    for (const auto & file : ambFilesAudioManager) {
        const auto extension = file.getFileExtension();
        const bool isAudio = extension.equalsIgnoreCase(".wav") || extension.equalsIgnoreCase(".aif")
                             || extension.equalsIgnoreCase(".aiff");

        if (!isAudio)
            continue;

        std::unique_ptr<juce::AudioFormatReader> reader(audioFormatManager.createReaderFor(file));
        if (reader == nullptr)
            continue;

        if (file.getFileNameWithoutExtension().contains("-direct-"))
            ++directFileCount;
        else
            ambisonicChannelCount += static_cast<int>(reader->numChannels);
    }

    // instead of numSourcesChanged, remove all sources and rebuild them from the current speaker setup
    for (auto source : mData.project.sources) {
        removeSource(source.key);
    }
    for (auto const & outputPatch : mData.speakerSetup.ordering) {
        if (!mData.speakerSetup.speakers[outputPatch].isDirectOutOnly) {
            auto const index{ outputPatch.get() };
            auto newSource{ std::make_unique<SourceData>() };
            auto const newSourceIndex{ static_cast<source_index_t>(outputPatch.get()) };

            mData.project.ordering.insert(index, newSourceIndex);
            mData.project.sources.add(newSourceIndex, std::move(newSource));
        }
    }
    // add direct out sources if needed
    int numDirectoutSpks{};
    std::vector<output_patch_t> directoutSrcIndexes;
    mData.appData.playerAmbisonicDirectOutSources.clear();
    for (auto const & spk : mData.speakerSetup.speakers) {
        if (spk.value->isDirectOutOnly) {
            ++numDirectoutSpks;
            directoutSrcIndexes.push_back(spk.key);
        }
    }
    if (numDirectoutSpks > 0) {
        for (int i{}; i < directFileCount; ++i) {
            if (i < directoutSrcIndexes.size()) {
                auto const index{ directoutSrcIndexes[i].get() };
                auto newSource{ std::make_unique<SourceData>() };
                auto const newSourceIndex{ static_cast<source_index_t>(directoutSrcIndexes[i].get()) };

                mData.project.ordering.insert(index, newSourceIndex);
                mData.project.sources.add(newSourceIndex, std::move(newSource));
            }
        }
        // add additional direct output sources if the speaker setup does not include enough.
        const auto additionalSourceCount = directFileCount - static_cast<int>(directoutSrcIndexes.size());
        for (int i = 0; i < additionalSourceCount; ++i) {
            auto const newDirectSrcIndex{ getFirstAvailableProjectSourceIndex() };
            auto const index{ newDirectSrcIndex.get() };

            auto newSource{ std::make_unique<SourceData>() };
            newSource->directOut = directoutSrcIndexes[static_cast<std::size_t>(i) % directoutSrcIndexes.size()];
            mData.project.ordering.insert(index, newDirectSrcIndex);
            mData.project.sources.add(newDirectSrcIndex, std::move(newSource));
        }
    }

    refreshAudioProcessor();
    audioParametersChanged(); // Make sure the size of the buffers does not reset to MAX_NUM_SAMPLES
    handleResetSourcesPositions();

    for (auto & speaker : mData.speakerSetup.speakers) {
        // update sources data from speakers position of speaker setup
        source_index_t const sourceIndex{ speaker.key.get() };
        if (mData.project.sources.contains(sourceIndex)) {
            auto source = mData.project.sources.getNode(sourceIndex);
            source.value->position = speaker.value->position;
            source.value->azimuthSpan = 0.0f;
            source.value->zenithSpan = 0.0f;

            auto & spatAlgorithm{ *mAudioProcessor->getSpatAlgorithm() };
            spatAlgorithm.updateSpatData(source.key, *source.value);
        }
    }

    // manage direct outputs speakers
    juce::Array<source_index_t> playerDirectOutSpeakers{};
    juce::Array<output_patch_t> speakerSetupDirectOutSpeakers{};

    for (auto & speaker : mData.speakerSetup.speakers) {
        if (speaker.value->isDirectOutOnly) {
            source_index_t const sourceIndex{ speaker.key.get() };
            playerDirectOutSpeakers.add(sourceIndex);
            speakerSetupDirectOutSpeakers.add(speaker.key);
        }
    }

    if (directFileCount > 0 && speakerSetupDirectOutSpeakers.size() == 0) {
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::WarningIcon,
            "Missing Direct out Speakers for the Ambisonic Player",
            "Some recorded direct out audio files could not be assigned to a Speaker Setup direct output. The "
            "current Speaker Setup needs at least one direct output for the Ambisonic Player to play them.",
            "OK");
    }

    const int assignmentCount = std::min(playerDirectOutSpeakers.size(), directFileCount);
    for (int i = 0; i < assignmentCount; ++i) {
        setSourceDirectOut(playerDirectOutSpeakers[i], speakerSetupDirectOutSpeakers[i]);
        setSourceState(playerDirectOutSpeakers[i], SliceState::normal);
    }

    // Manage Source colour
    for (auto & source : mData.project.sources) {
        if (source.value->directOut) {
            source.value->colour = mLookAndFeel.getSubColor();
            mSourceSliceComponents[source.key].setSourceColour(mLookAndFeel.getSubColor());
        } else {
            source.value->colour = mLookAndFeel.getSourceColor();
            mSourceSliceComponents[source.key].setSourceColour(mLookAndFeel.getSourceColor());
        }
    }

    refreshAudioProcessor();

    for (auto & source : mData.project.sources) {
        if (source.value->directOut) {
            mData.appData.playerAmbisonicDirectOutSources.push_back(source.key);
        }
    }
    refreshSourceSlices();

    // AmbiDec algo
    initAndConfigureAmbiDecAlgorithm(ambisonicChannelCount, directFileCount);

    refreshAudioProcessor();
}

//==============================================================================
void MainContentComponent::handleNewProjectForPlayer()
{
    [[maybe_unused]] auto const success{ loadProject(DEFAULT_PROJECT_FILE, true) };
}

//==============================================================================
void MainContentComponent::handleResetSourcesPositionsFromSpeakerView()
{
    handleResetSourcesPositions();
}

//==============================================================================
void MainContentComponent::handleKeepSVOnTopFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.keepSpeakerViewWindowOnTop };
    var = value;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowHallFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showHall };
    var = value;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSourceNumbersFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSourceNumbers };

    if (var != value) {
        var = value;
        refreshViewportConfig();
    }
}

//==============================================================================
void MainContentComponent::handleShowSpeakerNumbersFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    {
        juce::ScopedWriteLock const lock{ mLock };

        auto & var{ mData.appData.viewSettings.showSpeakerNumbers };
        var = value;
    }
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSpeakersFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    {
        juce::ScopedWriteLock const lock{ mLock };

        auto & var{ mData.appData.viewSettings.showSpeakers };
        var = value;
    }
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSpeakerTripletsFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedReadLock const readLock{ mLock };

    if (!mAudioProcessor || !mAudioProcessor->getSpatAlgorithm()
        || !mAudioProcessor->getSpatAlgorithm()->hasTriplets()) {
        return;
    }

    juce::ScopedWriteLock const writeLock{ mLock };
    mData.appData.viewSettings.showSpeakerTriplets = value;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSourceActivityFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSourceActivity };
    var = value;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSpeakerLevelFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSpeakerLevels };
    var = value;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleShowSphereOrCubeFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.appData.viewSettings.showSphereOrCube };
    var = value;
    refreshViewportConfig();
}

//==============================================================================
void MainContentComponent::handleGeneralMuteFromSpeakerView(bool value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto & var{ mData.speakerSetup.generalMute };

    if (var != value) {
        generalMuteButtonPressed();
    }
}

//==============================================================================
void MainContentComponent::handleWindowPositionFromSpeakerView(juce::String value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    value = value.removeCharacters("( )");
    auto posX = value.upToFirstOccurrenceOf(",", false, true).getIntValue();
    auto posY = value.fromFirstOccurrenceOf(",", false, true).getIntValue();

    auto & var{ mData.appData.speakerViewWindowPosition };

    var = juce::Point<int>(posX, posY);
}

//==============================================================================
void MainContentComponent::handleWindowSizeFromSpeakerView(juce::String value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    value = value.removeCharacters("( )");
    auto sizeX = value.upToFirstOccurrenceOf(",", false, true).getIntValue();
    auto sizeY = value.fromFirstOccurrenceOf(",", false, true).getIntValue();

    auto & var{ mData.appData.speakerViewWindowSize };

    var = juce::Point<int>(sizeX, sizeY);
}

//==============================================================================
void MainContentComponent::handleCameraPositionFromSpeakerView(juce::String value)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    value = value.removeCharacters("( )");
    auto lengthStr = value.fromLastOccurrenceOf(",", false, true);
    value = value.dropLastCharacters(lengthStr.length() + 1);
    auto elevationStr = value.fromLastOccurrenceOf(",", false, true);
    value = value.dropLastCharacters(elevationStr.length() + 1);
    auto azimuthStr = value.fromLastOccurrenceOf(",", false, true);

    auto azimuth = static_cast<radians_t>(juce::degreesToRadians(azimuthStr.getFloatValue()));
    auto elevation = static_cast<radians_t>(juce::degreesToRadians(elevationStr.getFloatValue()));
    auto length = lengthStr.getFloatValue() / 10.0f;

    auto camPolarVec = PolarVector(azimuth, elevation, length);
    auto camPos = Position(camPolarVec);

    mSpeakerViewComponent->setCameraPosition(camPos.getCartesian());
}

//==============================================================================
bool MainContentComponent::speakerViewShouldGrabFocus()
{
    return mSpeakerViewShouldGrabFocus;
}

//==============================================================================
void MainContentComponent::resetSpeakerViewShouldGrabFocus()
{
    mSpeakerViewShouldGrabFocus = false;
}

//==============================================================================
void MainContentComponent::savePlayerProject(juce::File & playerFilesFolder)
{
    JUCE_ASSERT_MESSAGE_THREAD;
    juce::ScopedWriteLock const lock{ mLock };

    auto playerMode{ mData.appData.playerMode };
    auto playerProjectFileName{ playerMode == PlayerMode::audio ? juce::String("player_project.xml")
                                                                : juce::String("ambisonic_player_project.xml") };
    auto const playerProjectFile{ playerFilesFolder.getFullPathName() + juce::File::getSeparatorString()
                                  + playerProjectFileName };
    const juce::File file{ playerProjectFile };

    if (file.exists()) {
        auto msg{ playerMode == PlayerMode::audio
                      ? juce::String("The Player Project file already exists. Would you like to overwrite it ?")
                      : juce::String(
                            "The Ambisonic Player Project file already exists. Would you like to overwrite it ?") };
        mScopeMessageBox
            = juce::AlertWindow::showScopedAsync(juce::MessageBoxOptions()
                                                     .withIconType(juce::AlertWindow::WarningIcon)
                                                     .withTitle("File exists")
                                                     .withMessage(msg)
                                                     .withButton("Overwrite", 1)
                                                     .withButton("Cancel", 0),
                                                 [this, file](int res) { savePlayerProjectCallback(res, file); });
    } else {
        applySavePlayerProject(file);
    }
}

//==============================================================================
void MainContentComponent::setPlayerMode(PlayerMode mode)
{
    mData.appData.playerMode = mode;
}

//==============================================================================
void MainContentComponent::resized()
{
    static constexpr auto MENU_BAR_HEIGHT = 20;

    JUCE_ASSERT_MESSAGE_THREAD;

    mMenuBar->setBounds(0, 0, getWidth(), MENU_BAR_HEIGHT);

    auto const availableBounds{ getLocalBounds().reduced(2).withTrimmedTop(MENU_BAR_HEIGHT) };

    // Lay out the speaker view and the vertical divider. (No divider since SpeakerView)
    Component * vComps[] = { mMainLayout.get(), nullptr };

    // Lay out side-by-side and resize the components' heights as well as widths.
    mVerticalLayout.layOutComponents(vComps,
                                     1,
                                     availableBounds.getX(),
                                     availableBounds.getY(),
                                     availableBounds.getWidth(),
                                     availableBounds.getHeight(),
                                     false,
                                     true);

    mBinauralInfosComponent->setBounds(157, 0, getWidth(), 20);
}

} // namespace gris
