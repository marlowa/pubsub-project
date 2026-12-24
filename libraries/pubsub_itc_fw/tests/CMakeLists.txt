# CMakeLists.txt for pubsub_itc_fw library unit tests

add_executable(pubsub_itc_fw_tests
    ApplicationAnnouncerTest.cpp
    ApplicationThreadTest.cpp
    BumpAllocatorTest.cpp
    CpuLayoutTest.cpp
    CpuPinningTest.cpp
    CpuRegistryTest.cpp
    ExternalWalSubscriberRegistryTest.cpp
    Crc32cTest.cpp
    SendsToGoneConnectionsTest.cpp
    MetricKeyTest.cpp
    PrometheusEndpointTest.cpp
    SingleWriterHistogramTest.cpp
    ThreadConfinementCheckTest.cpp
    EmptySlabQueueTest.cpp
    EventMessageTest.cpp
    ExpandablePoolAllocatorTest.cpp
    ExpandableSlabAllocatorTest.cpp
    FileLockTest.cpp
    FixedSizeMemoryPoolTest.cpp
    FwLogLevelTest.cpp
    GrowthReportingAllocatorTest.cpp
    HighResolutionClockTest.cpp
    IncrementalRehashMapTest.cpp
    InboundConnectionManagerTest.cpp
    InetAddressTest.cpp
    LockFreeMessageQueueTest.cpp
    LoggingConfigurationLoaderTest.cpp
    MappedSlotStoreTest.cpp
    MemoryLockingAllocatorTest.cpp
    MillisecondClockTest.cpp
    MirroredBufferTest.cpp
    NumaAwarePoolAllocatorTest.cpp
    OutboundConnectionTest.cpp
    PduFramerParserTest.cpp
    PduParserTest.cpp
    PduProtocolHandlerTest.cpp
    ProtocolHandlerInterfaceTest.cpp
    QuillLoggerTest.cpp
    ReactorTest.cpp
    ServiceRegistryTest.cpp
    ConnectionIDTest.cpp
    SlabAllocatorTest.cpp
    StringUtilsTest.cpp
    TcpAcceptorTest.cpp
    TcpConnectorTest.cpp
    TcpSocketTest.cpp
    TechnicalEventsSubscriptionTest.cpp
    TopicSubscriberChannelTest.cpp
    TlsContextTest.cpp
    TlsStateTest.cpp
    ThreadWithJoinTimeoutTest.cpp
    TimerTest.cpp
    DeadlineTableTest.cpp
    TimerArmingNumberTest.cpp
    TomlConfigurationTest.cpp
    WalCursorTest.cpp
    WalTest.cpp
    WalAppendHeapUseTest.cpp
    CatchUpTallyTest.cpp
    FileSystemUtilsTest.cpp
    FixedCapacityRingBufferTest.cpp
    WaitingSendQueueTest.cpp
    MessagesWaitingLimitTest.cpp
    BackgroundRecorderTest.cpp
    WalWriterReaderTest.cpp
    WallClockTest.cpp
    EpochStoreTest.cpp
    TradingDayOfFileTest.cpp
    LogEpochTableTest.cpp
    VoterPeerContactTest.cpp
    EpochRecordingTest.cpp
    ReplicatedWalTest.cpp
    ReplicatedWalCommandTest.cpp
    RecentAnswersTest.cpp
    LoggedCommandIdentifiersTest.cpp
    LoggedCommandIdentifiersBuilderTest.cpp
    WalCommandSearchTest.cpp
    UnansweredCommandStoreTest.cpp
    UnansweredCommandsTest.cpp
    GatheredWritingTest.cpp
    LastStateFileTest.cpp
    PacedResendTest.cpp
    WalFollowerClientTest.cpp
    WalFollowerServiceTest.cpp
    TestEventChannelTest.cpp
    TopicPublisherTest.cpp
    WalHandedOverFollowersTest.cpp
    LeaderEpochTest.cpp
    LeasePromiseStoreTest.cpp
    LeaseRulesTest.cpp
    LeaseSimulationTest.cpp
    PairLeaseAgentTest.cpp
    ComponentLeaseVotersTest.cpp
    HeldStatementFromAnotherPairTest.cpp
    HotPathThreadCountTest.cpp
    ComponentStatementStoreTest.cpp
)

target_link_libraries(pubsub_itc_fw_tests PRIVATE
    pubsub_itc_fw
    pubsub_itc_fw_test_helpers
    GTest::gtest_main
)

# WalAppendHeapUseTest.cpp replaces the global operator new and delete to count heap use, and declares them without
# noexcept, which the project's rules do not allow. A deallocation function is noexcept whether or not it says so, so
# the replacement means the same either way; Clang nevertheless reports that it differs from the declaration in <new>,
# and GCC does not.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set_source_files_properties(WalAppendHeapUseTest.cpp PROPERTIES COMPILE_OPTIONS "-Wno-implicit-exception-spec-mismatch")
endif()

target_include_directories(pubsub_itc_fw_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

if(NUMA_FOUND)
    target_compile_definitions(pubsub_itc_fw_tests PRIVATE HAVE_NUMA)
    target_link_libraries(pubsub_itc_fw_tests PRIVATE ${NUMA_LIBRARIES})
    target_include_directories(pubsub_itc_fw_tests PRIVATE ${NUMA_INCLUDE_DIRS})
    message(STATUS "NUMA support enabled for tests")
else()
    message(STATUS "NUMA library not found - NUMA tests will be skipped")
endif()

include(GoogleTest)
if(ENABLE_TSAN)
    gtest_discover_tests(pubsub_itc_fw_tests DISCOVERY_MODE PRE_TEST)
else()
    gtest_discover_tests(pubsub_itc_fw_tests)
endif()

# Install test executable -> bin
install(TARGETS pubsub_itc_fw_tests
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
