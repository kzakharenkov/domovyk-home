# Обробник звуку TensorFlow Lite Micro (microfrontend): PCM 16 кГц → 40 смуг кожні 10 мс.
# Вихідні файли — з pymicro-features 2.0.2 (саме ним microWakeWord рахує спектрограми під час
# тренування), тож ознаки на пристрої збігаються з тренувальними. Ліцензія Apache 2.0 (LICENSE),
# kissfft — BSD.
set(lib tensorflow/lite/experimental/microfrontend/lib)

idf_component_register(
    SRCS
        "${lib}/kiss_fft_int16.cc"
        "${lib}/fft.cc"
        "${lib}/fft_util.cc"
        "${lib}/filterbank.cc"
        "${lib}/filterbank_util.cc"
        "${lib}/frontend.cc"
        "${lib}/frontend_util.cc"
        "${lib}/log_lut.cc"
        "${lib}/log_scale.cc"
        "${lib}/log_scale_util.cc"
        "${lib}/noise_reduction.cc"
        "${lib}/noise_reduction_util.cc"
        "${lib}/pcan_gain_control.cc"
        "${lib}/pcan_gain_control_util.cc"
        "${lib}/window.cc"
        "${lib}/window_util.cc"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "kissfft"
)

# Як у setup.py pymicro-features
target_compile_options(${COMPONENT_LIB} PRIVATE -DFIXED_POINT=16 -Wno-error -Wno-unused-variable)
