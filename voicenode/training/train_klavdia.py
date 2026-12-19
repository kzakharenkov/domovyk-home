# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Тренування слова активації «Клавдія» (microWakeWord) на звичайному комп'ютері, без Colab.
# Та сама схема, що й у klavdia_microwakeword.ipynb. Кожен етап пропускається, якщо вже зроблений,
# тож після збою досить запустити скрипт ще раз.
#
#   venv\Scripts\python.exe train_klavdia.py [етап ...]
#   етапи: tts aug features config train export (типово — усі по черзі)
#
# Робоча тека — поточна. Очікує:
#   microWakeWord/            — репозиторій (pip install -e)
#   piper-sample-generator/   — репозиторій генератора (з модулем piper_train)
#   voices/                   — українські голоси Piper (.onnx + .onnx.json) і en_US-libritts_r-medium.pt
#   my_data/positive/*.wav    — «Клавдія» з мікрофона пристрою
#   my_data/negative/*.wav    — мова без «Клавдії»
#   negative_datasets/*.zip   — готові негативні набори microWakeWord
# Дані шуму (MIT RIR, AudioSet, FMA) і негативні набори — лише для особистого некомерційного використання.

import os
import sys
import glob
import shutil
import subprocess
import zipfile
from pathlib import Path

STEPS = ['tts', 'aug', 'features', 'config', 'train', 'export']
PY = sys.executable

UK_VOICES = ['uk_UA-lada-x_low', 'uk_UA-mykyta-high', 'uk_UA-oleksa-high',
             'uk_UA-tetiana-high', 'uk_UA-ukrainian_tts-medium']


def log(msg):
    print(f'\n=== {msg}', flush=True)


def run(cmd, env=None):
    print('$', ' '.join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=env)


# ---------------------------------------------------------------- синтетичні голоси

def stepTts():
    env = dict(os.environ, PYTHONPATH=os.path.abspath('piper-sample-generator'))
    gen = [PY, '-m', 'piper_sample_generator']

    if len(glob.glob('generated_samples/uk/*.wav')) < 3000:
        log('синтез: українські голоси')
        Path('uk_texts.txt').write_text('Клавдія\nКлавдія!\nКлавдія?\nКлавдія.\nКлавдія,\n', encoding='utf-8')
        models = []
        for v in UK_VOICES:
            models += ['--model', f'voices/{v}.onnx']
        run(gen + ['uk_texts.txt', *models, '--max-samples', '3000',
                   '--length-scales', '0.8', '0.9', '1.0', '1.1', '1.25',
                   '--noise-scales', '0.5', '0.667', '0.8', '1.0',
                   '--noise-scale-ws', '0.6', '0.8', '1.0',
                   '--output-dir', 'generated_samples/uk'], env)

    # Англійський генератор (.pt) вантажиться через pickle — лише якщо явно увімкнено (MWW_EN=1)
    if os.environ.get('MWW_EN') == '1' and len(glob.glob('generated_samples/en/*.wav')) < 1500:
        log('синтез: англійський генератор (різні тембри)')
        Path('en_texts.txt').write_text('Klavdiya\nKlav dee ya\nKlavdiia\nKlahv-dee-yah\n', encoding='utf-8')
        run(gen + ['en_texts.txt', '--model', 'voices/en_US-libritts_r-medium.pt',
                   '--max-samples', '1500', '--batch-size', '10', '--max-speakers', '800',
                   '--output-dir', 'generated_samples/en'], env)

    print('uk:', len(glob.glob('generated_samples/uk/*.wav')), ' en:', len(glob.glob('generated_samples/en/*.wav')))


# ---------------------------------------------------------------- дані для аугментації

def saveDataset(rows, outDir, ext):
    import numpy as np
    import scipy.io.wavfile
    from tqdm import tqdm
    os.makedirs(outDir, exist_ok=True)
    for row in tqdm(rows):
        name = row['audio']['path'].replace('\\', '/').split('/')[-1]
        for e in ext:
            name = name.replace(e, '.wav')
        scipy.io.wavfile.write(os.path.join(outDir, name), 16000, (row['audio']['array'] * 32767).astype(np.int16))


def download(url, path):
    if not os.path.exists(path) or os.path.getsize(path) == 0:
        run(['curl', '-sSL', '--retry', '5', '-C', '-', '-o', path, url])


def stepAug():
    import datasets

    if not os.path.exists('mit_rirs/.done'):
        log('MIT RIR — відлуння кімнат')
        rir = datasets.load_dataset('davidscripka/MIT_environmental_impulse_responses', split='train', streaming=True)
        saveDataset(rir, 'mit_rirs', [])
        Path('mit_rirs/.done').touch()

    if not os.path.exists('audioset_16k/.done'):
        log('AudioSet — побутові звуки')
        os.makedirs('audioset', exist_ok=True)
        # Набір тепер лежить файлами Parquet (FLAC усередині); беремо один, ~500 кліпів по 10 с
        download('https://huggingface.co/datasets/agkphysics/AudioSet/resolve/main/data/bal_train/09.parquet',
                 'audioset/09.parquet')
        import io
        import numpy as np
        import librosa
        import pyarrow.parquet as pq
        import scipy.io.wavfile
        import soundfile as sf
        from tqdm import tqdm
        os.makedirs('audioset_16k', exist_ok=True)
        pf = pq.ParquetFile('audioset/09.parquet')
        for g in range(pf.num_row_groups):
            for row in tqdm(pf.read_row_group(g, columns=['audio']).to_pylist()):
                try:
                    audio, rate = sf.read(io.BytesIO(row['audio']['bytes']), dtype='float32', always_2d=True)
                except Exception as e:
                    print('пропущено', row['audio']['path'], e)
                    continue
                audio = librosa.resample(audio.mean(axis=1), orig_sr=rate, target_sr=16000)
                name = os.path.basename(row['audio']['path']).replace('.flac', '.wav')
                scipy.io.wavfile.write(os.path.join('audioset_16k', name), 16000,
                                       (np.clip(audio, -1, 1) * 32767).astype(np.int16))
        Path('audioset_16k/.done').touch()

    if not os.path.exists('fma_16k/.done'):
        log('FMA — музика')
        os.makedirs('fma', exist_ok=True)
        download('https://huggingface.co/datasets/mchl914/fma_xsmall/resolve/main/fma_xs.zip', 'fma/fma_xs.zip')
        zipfile.ZipFile('fma/fma_xs.zip').extractall('fma')
        ds = datasets.Dataset.from_dict({'audio': [str(i) for i in Path('fma/fma_small').glob('**/*.mp3')]})
        ds = ds.cast_column('audio', datasets.Audio(sampling_rate=16000))
        saveDataset(ds, 'fma_16k', ['.mp3'])
        Path('fma_16k/.done').touch()

    for f in ['dinner_party', 'dinner_party_eval', 'no_speech', 'speech']:
        if not os.path.isdir(f'negative_datasets/{f}'):
            log(f'розпаковка negative_datasets/{f}.zip')
            zipfile.ZipFile(f'negative_datasets/{f}.zip').extractall('negative_datasets')


# ---------------------------------------------------------------- спектрограми

def makeAugmenter():
    from microwakeword.audio.augmentation import Augmentation
    return Augmentation(augmentation_duration_s=3.2,
                        augmentation_probabilities={
                            'SevenBandParametricEQ': 0.1,
                            'TanhDistortion': 0.1,
                            'PitchShift': 0.1,
                            'BandStopFilter': 0.1,
                            'AddColorNoise': 0.1,
                            'AddBackgroundNoise': 0.75,
                            'Gain': 1.0,
                            'RIR': 0.5,
                        },
                        impulse_paths=['mit_rirs'],
                        background_paths=['fma_16k', 'audioset_16k'],
                        background_min_snr_db=-5,
                        background_max_snr_db=10,
                        min_jitter_s=0.195,
                        max_jitter_s=0.205)


def makeFeatures(clips, augmenter, outRoot, trainRepeat, evalRepeat):
    from mmap_ninja.ragged import RaggedMmap
    from microwakeword.audio.spectrograms import SpectrogramGeneration

    for split, splitName in [('training', 'train'), ('validation', 'validation'), ('testing', 'test')]:
        outDir = os.path.join(outRoot, split, 'wakeword_mmap')
        if os.path.exists(outDir):
            continue
        log(f'спектрограми {outRoot}/{split}')
        os.makedirs(os.path.dirname(outDir), exist_ok=True)
        spectrograms = SpectrogramGeneration(clips=clips, augmenter=augmenter,
                                             slide_frames=1 if split == 'testing' else 10, step_ms=10)
        RaggedMmap.from_generator(out_dir=outDir,
                                  sample_generator=spectrograms.spectrogram_generator(
                                      split=splitName, repeat=trainRepeat if split == 'training' else evalRepeat),
                                  batch_size=100, verbose=True)


def stepFeatures():
    from mmap_ninja.ragged import RaggedMmap
    from microwakeword.audio.clips import Clips
    from microwakeword.audio.spectrograms import SpectrogramGeneration

    augmenter = makeAugmenter()

    tts = Clips(input_directory='generated_samples', file_pattern='*/*.wav',
                max_clip_duration_s=None, remove_silence=False, random_split_seed=10, split_count=0.1)
    makeFeatures(tts, augmenter, 'generated_augmented_features', trainRepeat=2, evalRepeat=1)

    real = Clips(input_directory='my_data/positive', file_pattern='*.wav',
                 max_clip_duration_s=None, remove_silence=False, random_split_seed=10, split_count=0.1)
    makeFeatures(real, augmenter, 'real_augmented_features', trainRepeat=25, evalRepeat=10)

    negDir = 'my_negative_features/training/negative_mmap'
    if not os.path.exists(negDir):
        log('спектрограми власних негативних записів')
        os.makedirs(os.path.dirname(negDir), exist_ok=True)
        # Записи хибних спрацювань (1,2 с) — ще й з аугментацією (шум, відлуння, гучність) MWW_NEGREP разів:
        # модель має вчити тип звуку (розмова поруч, удар посуду), а не конкретний файл
        rep = int(os.environ.get('MWW_NEGREP', 5))
        neg = Clips(input_directory='my_data/negative', file_pattern='*.wav',
                    max_clip_duration_s=None, remove_silence=False)
        RaggedMmap.from_generator(out_dir=negDir,
                                  sample_generator=SpectrogramGeneration(
                                      clips=neg, augmenter=makeAugmenter() if rep > 1 else None,
                                      split_spectrogram_duration_s=3.0,
                                      step_ms=10).spectrogram_generator(split=None, repeat=rep),
                                  batch_size=10, verbose=True)


# ---------------------------------------------------------------- тренування

def stepConfig():
    import yaml
    config = {
        'window_step_ms': 10,
        'train_dir': 'trained_models/wakeword',
        'features': [
            {'features_dir': 'generated_augmented_features', 'sampling_weight': 2.0, 'penalty_weight': 1.0,
             'truth': True, 'truncation_strategy': 'truncate_start', 'type': 'mmap'},
            # Голос користувача — головне джерело; вага більша за синтетичні
            {'features_dir': 'real_augmented_features', 'sampling_weight': 3.0, 'penalty_weight': 1.0,
             'truth': True, 'truncation_strategy': 'truncate_start', 'type': 'mmap'},
            # Власні негативи — кілька десятків записів серед годин загальних наборів: з вагою 3 модель
            # на них майже не зважала (2026-11-17 дотренування не придушило удар посуду)
            {'features_dir': 'my_negative_features', 'sampling_weight': float(os.environ.get('MWW_NEGW', 10)),
             'penalty_weight': 1.0,
             'truth': False, 'truncation_strategy': 'random', 'type': 'mmap'},
            {'features_dir': 'negative_datasets/speech', 'sampling_weight': 10.0, 'penalty_weight': 1.0,
             'truth': False, 'truncation_strategy': 'random', 'type': 'mmap'},
            {'features_dir': 'negative_datasets/dinner_party', 'sampling_weight': 10.0, 'penalty_weight': 1.0,
             'truth': False, 'truncation_strategy': 'random', 'type': 'mmap'},
            {'features_dir': 'negative_datasets/no_speech', 'sampling_weight': 5.0, 'penalty_weight': 1.0,
             'truth': False, 'truncation_strategy': 'random', 'type': 'mmap'},
            # Чверть запису «вечірки» (2,4 год замість 9,7): повний на перевірці розрізається на
            # вікна, що перекриваються, і займає 5–6 ГБ ОЗП
            {'features_dir': 'negative_datasets/dinner_party_eval_small', 'sampling_weight': 0.0, 'penalty_weight': 1.0,
             'truth': False, 'truncation_strategy': 'split', 'type': 'mmap'},
        ],
        'training_steps': [int(os.environ.get('MWW_STEPS', 10000))],
        'positive_class_weight': [1],
        'negative_class_weight': [20],
        'learning_rates': [0.001],
        'batch_size': 128,
        'time_mask_max_size': [0],
        'time_mask_count': [0],
        'freq_mask_max_size': [0],
        'freq_mask_count': [0],
        'eval_step_interval': int(os.environ.get('MWW_EVAL', 500)),
        'clip_duration_ms': 1500,
        'target_minimization': 0.9,
        'minimization_metric': None,
        'maximization_metric': 'average_viable_recall',
    }
    with open('training_parameters.yaml', 'w') as f:
        yaml.dump(config, f)
    print('кроків:', config['training_steps'][0])


def stepTrain():
    log('тренування')
    run([PY, '-m', 'microwakeword.model_train_eval',
         '--training_config=training_parameters.yaml',
         '--train', '1',
         '--restore_checkpoint', '1',
         '--test_tf_nonstreaming', '0',
         '--test_tflite_nonstreaming', '0',
         '--test_tflite_nonstreaming_quantized', '0',
         '--test_tflite_streaming', '0',
         '--test_tflite_streaming_quantized', '1',
         '--use_weights', 'best_weights',
         'mixednet',
         '--pointwise_filters', '64,64,64,64',
         '--repeat_in_block', '1, 1, 1, 1',
         '--mixconv_kernel_sizes', '[5], [7,11], [9,15], [23]',
         '--residual_connection', '0,0,0,0',
         '--first_conv_filters', '32',
         '--first_conv_kernel_size', '5',
         '--stride', '3'])


def stepExport():
    src = 'trained_models/wakeword/tflite_stream_state_internal_quant/stream_state_internal_quant.tflite'
    os.makedirs('klavdia_model', exist_ok=True)
    shutil.copy(src, 'klavdia_model/klavdia.tflite')
    for f in glob.glob('trained_models/wakeword/**/*.txt', recursive=True) + \
             glob.glob('trained_models/wakeword/**/*.json', recursive=True) + \
             glob.glob('trained_models/wakeword/**/*.yaml', recursive=True):
        rel = os.path.relpath(f, 'trained_models/wakeword').replace(os.sep, '__')
        shutil.copy(f, os.path.join('klavdia_model', rel))
    print('модель:', os.path.abspath('klavdia_model/klavdia.tflite'), os.path.getsize(src), 'байт')


if __name__ == '__main__':
    steps = sys.argv[1:] or STEPS
    for s in steps:
        globals()['step' + s.capitalize()]()
    log('готово')
