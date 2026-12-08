.. _twister_power_harness:

Power
#####

The ``power`` harness is used to measure and validate the current consumption.
It integrates with 'pytest' to perform automated data collection and analysis using a hardware power monitor.

The harness executes the following steps:

1. Initializes a power monitoring device (e.g., ``stm_powershield``) via the ``PowerMonitor`` abstract interface.
#. Starts current measurement for a defined ``measurement_duration``.
#. Collects raw current waveform data.
#. Uses a peak detection algorithm to segment data into defined execution phases based on power transitions.
#. Computes RMS current values for each phase using a utility function.
#. Compares the computed values with user-defined expected RMS values.

.. code-block:: yaml

    harness: power
    harness_config:
      fixture: pm_probe
      power_measurements:
        elements_to_trim: 100
        min_peak_distance: 40
        min_peak_height: 0.008
        peak_padding: 40
        measurement_duration: 6
        num_of_transitions: 4
        expected_rms_values: [56.0, 4.0, 1.2, 0.26, 140]
        tolerance_percentage: 20

- **elements_to_trim** – Number of samples to discard at the start of measurement to eliminate noise.
- **min_peak_distance** – Minimum distance between detected current peaks (helps detect distinct transitions).
- **min_peak_height** – Minimum current threshold to qualify as a peak (in amps).
- **peak_padding** – Number of samples to extend around each detected peak.
- **measurement_duration** – Total time (in seconds) to record current data.
- **num_of_transitions** – Expected number of power state transitions in the DUT during test execution.
- **expected_rms_values** – Target RMS values for each identified execution phase (in milliamps).
- **tolerance_percentage** – Allowed deviation percentage from the expected RMS values.

General ADC measurements
************************

The ``general_powershield`` probe uses a second DUT with a pre-installed ADC monitor image.
The ``pm.soc.measure.general_adc`` test reserves this monitor through ``required_devices``.
It exports route current in milliamps instead of applying the STM probe's RMS validation.
Single-ended channel pairs also export rail voltage in millivolts and power in milliwatts.
Differential routes use the signed reading from ``channels_p`` to calculate current;
they do not require a separate reading from ``channels_n``. Since a differential shunt
reading does not provide the rail voltage, these routes do not export voltage or power.

Configure the power shield DUTs
================================

The general ADC probe needs two DUTs:

* the primary DUT running the test image; and
* a second DUT running the ADC monitor image from the power shield
  application.

For hardware testing, register both boards in the Twister hardware map. Use
one shared, parameterized fixture to keep the electrically paired boards
together. The fixture name is local to the hardware map; ``power_pair`` is
only an example.

The ``platform`` field is required for each hardware-map entry so Twister can
identify the board and select its build and runner settings. It is not needed
in the ``required_devices`` entry when the monitor uses the same platform as
the primary DUT. If the monitor uses a different board, set its actual
platform in the hardware map and add ``platform`` to ``required_devices``.

.. code-block:: yaml

   - connected: true
     id: dut-main
     platform: mimxrt1060_evk@C/mimxrt1062/qspi
     serial: /dev/ttyACM0
     fixtures:
       - power_pair:lab1

   - connected: true
     id: dut-power-shield
     platform: mimxrt1060_evk@C/mimxrt1062/qspi
     serial: /dev/ttyACM1
     fixtures:
       - power_pair:lab1

Build and flash the ADC monitor image from the power shield application
onto the monitor DUT. The primary DUT and monitor DUT must be wired according
to the selected route configuration in ``probe_settings.yaml``.

When the test is declared as a Twister pytest test, reserve the monitor DUT
with a required-device entry matching the same fixture parameter:

.. code-block:: yaml

   harness: pytest
   harness_config:
     fixture: power_pair:lab1
     required_devices:
       - fixture:
           - power_pair:lab1

The probe and measurement settings can be supplied on the pytest command line.
This is useful when running the harness directly or when the test YAML does
not provide ``pytest_args``:

.. code-block:: console

   pytest scripts/pylib/power-twister-harness/test_power.py \
     --probe-class general_powershield \
     --testdata '{"elements_to_trim":100,"min_peak_distance":40,"min_peak_height":0.008,"peak_padding":40,"measurement_duration":20,"num_of_transitions":6,"expected_rms_values":[],"tolerance_percentage":20}'

The ``--probe-class general_powershield`` option selects the ADC monitor
implementation. The ``--testdata`` option is required by the pytest fixture
and must contain all eight measurement keys. A direct pytest run still needs
the Twister harness ``duts`` fixture, or an equivalent fixture supplied by the
caller, to provide the primary and monitor DUT adapters.

Missing channel data, malformed readings, and incomplete sample counts fail the measurement.
They are not converted into zero-valued measurements. A valid zero ADC reading is accepted.
