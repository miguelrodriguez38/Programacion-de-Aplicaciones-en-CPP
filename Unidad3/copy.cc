#include <filesystem>
#include <cstdlib>
#include <print>
#include <string>
#include <sys/stat.h>
#include <expected>
#include <system_error>
#include <fcntl.h>    // open() y sus flags
#include <unistd.h>   // read(), write(), close()
#include <format>     // std::format
#include <cerrno>     // errno
#include <array>
#include <sstream>
#include <optional>
#include <csignal>
#include <sys/wait.h>
#include <thread>
#include <stop_token>
#include <ctime>
#include <cstring>
#include <functional>


void print_usage() {
    std::println(stderr, "uso: copy [-z | -j | -x] ORIGEN DESTINO");
}



struct Options {
    enum class CompressionType { NONE, GZIP, BZIP2, XZ };

    CompressionType compression = CompressionType::NONE;
    std::string src_path;
    std::string dest_path;
};

std::string get_compression_command(Options::CompressionType compression) {
    switch (compression) {
        case Options::CompressionType::GZIP:  return "gzip";
        case Options::CompressionType::BZIP2: return "bzip2";
        case Options::CompressionType::XZ:    return "xz";
        default:                              return "";
    }
}

std::string get_compression_extension(Options::CompressionType compression) {
    switch (compression) {
        case Options::CompressionType::GZIP:  return ".gz";
        case Options::CompressionType::BZIP2: return ".bz2";
        case Options::CompressionType::XZ:    return ".xz";
        default:                              return "";
    }
}

enum class ParseArgsError {
    unknown_option,
    multiple_compression_options,
    missing_arguments,
    too_many_arguments
};


std::expected<Options, ParseArgsError> parse_arguments(int argc, char* argv[]) {
    Options options;
    int compresiones = 0;

    for ( int opt; (opt = getopt(argc, argv, ":zjx")) != -1;) {
        switch(opt) {
            case 'z': options.compression = Options::CompressionType::GZIP; compresiones++; break;
            case 'j': options.compression = Options::CompressionType::BZIP2; compresiones++; break;
            case 'x': options.compression = Options::CompressionType::XZ; compresiones++; break;
            default : return std::unexpected(ParseArgsError::unknown_option);
        }
    }
    if ( compresiones > 1) {
        return std::unexpected(ParseArgsError::multiple_compression_options);
    }


    int restantes = argc - optind; // Calcular aquellos que no son comandos commo ORIGEN Y DESTINO ( argumentos )
    if (restantes > 2 ) {
        return std::unexpected(ParseArgsError::too_many_arguments);
    }
    if ( restantes < 2 ) {
        return std::unexpected(ParseArgsError::missing_arguments);
    }

    options.src_path = argv[optind]; // optind contiene el indice del primer argumento que no es opcion
    options.dest_path = argv[optind + 1];

    return options;
}

std::optional<std::string> find_command(const std::string& command) {
    auto path = getenv("PATH");
    if (!path) {
        return std::nullopt;
    }
   
    std::stringstream ss(path);
    std::string dir;
    while ( std::getline(ss, dir, ':')) { // llega hasta los dos puntos y se guarda en dir
        std::string full = dir + "/" + command;
        if (access(full.c_str(), X_OK) == 0) {
            return full;
        } 
    }
    return std::nullopt;
}



bool is_directory(const std::string& path) {
    struct stat st;
    if(stat(path.c_str(), &st) == -1) {
        return false;
    } else {
        if (S_ISDIR(st.st_mode)) {
            return true;
        } else {
            return false;
        }
    }
}

bool is_same_file(const std::string& src_path, const std::string& dest_path) {
    struct stat st_src;
    struct stat st_dest;
    if(stat(src_path.c_str(), &st_src) == -1) {
        return false;
    } 
    if(stat(dest_path.c_str(), &st_dest) == -1) {
        return false;
    }
    if ( st_src.st_dev == st_dest.st_dev && st_src.st_ino == st_dest.st_ino ) {
        return true;
    }
    return false;
}



std::unexpected<std::system_error> system_error_from_errno(std::string context) {
    return std::unexpected(std::system_error(errno, std::system_category(), context));
}


std::expected<off_t, std::system_error> get_file_size(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) == -1) {
        return system_error_from_errno("Error al obtener el tamaño de " + path);
    }
    return st.st_size;
}

std::expected<void, std::system_error> copy_file(const std::string& src_path, const std::string& dest_path, std::stop_token stop_token, mode_t dst_perms = 0644) { //el 0644 es un valor por defecto , son los permisos con los que se creará eñl archivo
    int src_fd = open(src_path.c_str(), O_RDONLY);  //abrir el origen con O_RDONLY que es solo lectura
    if (src_fd == -1) {
        return system_error_from_errno("Error al abrir el archivo de origen");
    }

    int dest_fd = open(dest_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, dst_perms);  //abrir el destino con O_WRONLY | O_CREAT | O_TRUNC, dst_perms, que es Write only, si no existe crealo con los permisos dst_perms y si existe pues sobreescribe
    if (dest_fd == -1) {
        auto error = system_error_from_errno("Error al abrir el archivo de destino");
        close(src_fd); // cerramos el origen también, se exige cerrarlo todo
        return error; // se devuelve el error creado con la funcion system_error_from_errno del tipo std::system_error
    }

    constexpr std::size_t BLOCK_SIZE = 128 * 1024;
    std::array<char, BLOCK_SIZE> buffer;

    while (true) {
        if (stop_token.stop_requested()) {
            close(dest_fd);
            close(src_fd);
            return std::unexpected(std::system_error(ECANCELED, std::system_category(), "Copia cancelada"));
        }
        ssize_t bytes_read = read(src_fd, buffer.data(), buffer.size());
        if (bytes_read == -1) {
            auto error = system_error_from_errno("Error al leer del archivo de origen");
            close(dest_fd); //Se cierran ambos archivos
            close(src_fd);
            return error;
        }
        if (bytes_read == 0) {
            break;   // fin de archivo
        }

        ssize_t total_written = 0;
        while (total_written < bytes_read) {  // llevo x writes escritos
            ssize_t bytes_written = write(dest_fd, buffer.data() + total_written, bytes_read - total_written); // write no garantiza escribirlos todos de golpe
            if (bytes_written == -1) {
                auto error = system_error_from_errno("Error al escribir en el archivo de destino");
                close(dest_fd);
                close(src_fd);
                return error;
                //buffer.data() + total_written --> Desde que parte arranco del bufer
                //bytes_read - total_written --> Cuantos bytes pedir que son los que hacen falta
            }
            total_written += bytes_written; // apuntas lo que write ha escrito 
            //write es lazy es decir no hace todo
        }
    }
   

    close(dest_fd); // cierras ambos archivos
    close(src_fd);
    return {}; // significa todo ha ido , void sin nada dentro
}

std::expected<void, std::system_error> copy_file_compressed( const std::string& src_path, const std::string& dest_path, const std::string& compression_path, std::stop_token stop_token) {
    int src_fd = open(src_path.c_str(), O_RDONLY);
    if (src_fd == -1 ) {
        return system_error_from_errno("Error al abrir el archivo origen");
    }
    int pipe_fds[2];

    if ( pipe(pipe_fds) == -1 ) {
        auto error = system_error_from_errno("Error al crear la tuberia");
        close(src_fd);
        return error;
    }
    constexpr std::size_t BLOCK_SIZE = 128 * 1024;
    std::array<char, BLOCK_SIZE> buffer;

    pid_t pid = fork();

    if ( pid == -1 ) {
        auto error = system_error_from_errno("Error al hacer fork");
        close(src_fd);
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return error;
    } else if ( pid == 0 ) {
        mode_t dst_perms = 0644;
        close(src_fd);
        close(pipe_fds[1]);
        if (dup2(pipe_fds[0], STDIN_FILENO) == -1 ) {
            _exit(125);
        }
        close(pipe_fds[0]);
        int dest_fd = open(dest_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, dst_perms );
        if ( dest_fd == -1 ) {
            _exit(125);
        }
        if (dup2(dest_fd, STDOUT_FILENO) == -1 ) {
            _exit(125);
        }
        close(dest_fd);
        sigset_t empty_set;
        sigemptyset(&empty_set);


        if ( pthread_sigmask(SIG_SETMASK, &empty_set, nullptr) != 0 ) {
            _exit(125);
        }
        char* args[] = { 
            const_cast<char*>(compression_path.c_str()), 
            nullptr 
        };
        execv(compression_path.c_str(), args);
        if ( errno == ENOENT ) _exit(127);
        if ( errno == EACCES || errno == ENOEXEC ) _exit(126);
        _exit(125);
    } else if ( pid > 0 ) {
        close(pipe_fds[0]);
        while(true) {
            if (stop_token.stop_requested()) {
                close(src_fd);
                close(pipe_fds[1]);
                waitpid(pid, nullptr, 0);
                return std::unexpected(std::system_error(ECANCELED, std::system_category(), "Copia cancelada"));
            }
            ssize_t bytes_read = read(src_fd, buffer.data(), buffer.size());
            if ( bytes_read == -1 ) {
                auto error = system_error_from_errno("Error al leer el archivo origen");
                close(src_fd);
                close(pipe_fds[1]);
                waitpid(pid, nullptr, 0);
                return error;
            }

            if ( bytes_read == 0 ) {
                break;
            }

            ssize_t total_written = 0;
            while ( total_written < bytes_read ) {
                ssize_t bytes_written = write(pipe_fds[1], buffer.data() + total_written, bytes_read - total_written);
                if (bytes_written == -1) {
                    auto error = system_error_from_errno("Error al escribir en el archivo de destino");
                    close(src_fd);
                    close(pipe_fds[1]);
                    waitpid(pid, nullptr, 0);
                    return error;
                }
                total_written += bytes_written;
            }
        }
        close(src_fd);
        close(pipe_fds[1]);
        int status;
        if (waitpid(pid, &status, 0) == -1) {
            return system_error_from_errno("Error al esperar al hijo");
        }
        if(WIFEXITED(status)) {
            int codigo_salida = WEXITSTATUS(status);
            if ( codigo_salida == 0 ) {
                return {};
            }
            if ( codigo_salida == 127 ) {
                return std::unexpected(std::system_error( ENOENT, std::generic_category(), "No se encontró el ejecutable"));
            }
            if (codigo_salida == 126 ) {
                return std::unexpected(std::system_error( EACCES, std::generic_category(), "No se puedo ejecutar el programa"));
            }
                return std::unexpected(std::system_error(EIO, std::system_category(),std::format("El compresor terminó con el código {}", codigo_salida)));
        }
        if (WIFSIGNALED(status)) {
                int codigo_salida_hijo = WTERMSIG(status);
                return std::unexpected(std::system_error(EIO, std::generic_category(), std::format( "El hijo terminó por la señal {}", codigo_salida_hijo)));
        }   

    }
    return {};
}

std::expected<sigset_t, std::system_error> block_signals() {
    sigset_t signal_set;
    sigemptyset(&signal_set);
    sigaddset(&signal_set, SIGINT);

    int error = pthread_sigmask(SIG_BLOCK, &signal_set, nullptr);
    if (error != 0) {
        return std::unexpected(std::system_error(error, std::system_category(),
                                                  "No se pudieron bloquear las señales"));
    }
    return signal_set;
}


void wait_for_signals(std::stop_token stop_token, sigset_t signal_set, std::stop_source copy_stop) {
    try {
        while (!stop_token.stop_requested()) {
            siginfo_t signal_info;
            timespec timeout {
                .tv_sec = 0,
                .tv_nsec = 100'000'000
            };
            int signo = sigtimedwait(&signal_set, &signal_info, &timeout);
            if ( signo == -1 ) {
                if (errno == EAGAIN || errno == EINTR) {
                    continue;
                }
                std::println(stderr, "copy: error al esperar señales: {}", std::strerror(errno));
                return;
            }

            if ( signo == SIGINT ) {
                copy_stop.request_stop();
            }
        }
    }
    catch (const std::exception &e) {
        std::println(stderr, "Error inesperado {}", e.what());
    }
    catch (...) {
        std::println(stderr, "Error desconocido en el hilo de señales");
    }
}

void copy_worker(std::string src_path, std::string dest_path,
                 std::optional<std::string> compression_path,
                 bool& failed, std::stop_token stop_token) {
    try {
        std::expected<void, std::system_error> result;
        if (compression_path) {
            result = copy_file_compressed(src_path, dest_path, *compression_path, stop_token);
        } else {
            result = copy_file(src_path, dest_path, stop_token);
        }

        if (!result) {
            if (result.error().code() == std::errc::operation_canceled) {
                std::println(stderr, "copy: copia cancelada");
            } else {
                std::println(stderr, "copy: {}", result.error().what());
            }
            failed = true;
        } else if (compression_path) { // la copia salio bien entonces imprimo las estdisticas
            auto original = get_file_size(src_path);
            auto comprimido = get_file_size(dest_path);
            if (!original) {
                std::println(stderr, "copy: {}", original.error().what());
            } else if (!comprimido) {
                std::println(stderr, "copy: {}", comprimido.error().what());
            } else {
                double porcentaje = 0.0;
                if (*original > 0) {   // evitar dividir entre 0
                    porcentaje = 100.0 - (*comprimido * 100.0 / *original); // Regla de 3, si el original es el 100% cuanto es el comprimido
                }
                std::println("copy: tamaño original: {} bytes", *original);
                std::println("copy: tamaño comprimido: {} bytes", *comprimido);
                std::println("copy: compresión: {} %", porcentaje);
            }
        }
    }
    catch (const std::exception& e) {
        failed = true;
        std::println(stderr, "Error inesperado {}", e.what());
    }
    catch (...) {
        failed = true;
        std::println(stderr, "Error inesperado");
    }
}

int protected_main(int argc, char* argv[]) {
    sigset_t sigpipe_set;
    sigemptyset(&sigpipe_set);
    sigaddset(&sigpipe_set, SIGPIPE);
    if (sigprocmask(SIG_BLOCK, &sigpipe_set, nullptr) == -1) {
        std::println(stderr, "copy: error: no se pudo bloquear SIGPIPE");
        return EXIT_FAILURE;
    }
    auto arguments_result = parse_arguments(argc, argv);
    if (!arguments_result.has_value()) {
    switch (arguments_result.error()) {
        case ParseArgsError::unknown_option:
            std::println(stderr, "copy: error: opción desconocida"); break;
        case ParseArgsError::multiple_compression_options:
            std::println(stderr, "copy: error: solo se admite una opción de compresión"); break;
        case ParseArgsError::missing_arguments:
            std::println(stderr, "copy: error: faltan argumentos"); break;
        case ParseArgsError::too_many_arguments:
            std::println(stderr, "copy: error: demasiados argumentos"); break;
    }
    print_usage();
    return EXIT_FAILURE;
    }
    Options options = arguments_result.value();


    // Comprobar que el compresor está instalado
    std::optional<std::string> compression_path;
    if (options.compression != Options::CompressionType::NONE) {
        std::string comando = get_compression_command(options.compression);
        compression_path = find_command(comando);
        if (!compression_path) {
            std::println(stderr, "copy: error: {} no está instalado", comando);
            return EXIT_FAILURE;
        }
    }
    std::string src_path  = options.src_path;
    std::string dest_path = options.dest_path;
    if (is_directory(dest_path)) {
        std::filesystem::path src{src_path};
        std::filesystem::path dest{dest_path};
        dest /= src.filename(); 
        dest_path = dest.string();
    }
    dest_path += get_compression_extension(options.compression);
    if (is_same_file(src_path, dest_path)) {
        std::println(stderr, "copy: ORIGEN y DESTINO son el mismo archivo");
        return EXIT_FAILURE;
    }


    auto signal_set = block_signals();
    if (!signal_set) {
        std::println(stderr, "copy: error: {}", signal_set.error().what());
        return EXIT_FAILURE;
    }

    std::stop_source copy_stop;
    std::jthread signal_thread(wait_for_signals, *signal_set, copy_stop);



    bool copy_failed = false;
    {
        std::jthread copy_thread(copy_worker, src_path, dest_path, compression_path,
                                 std::ref(copy_failed), copy_stop.get_token());
    }   // al cerrar este ámbito se espera a que la copia termine

    if (copy_failed) {
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int main (int argc, char* argv[]) {
    try{
        return protected_main(argc, argv);
    }
    catch (const std::system_error & e) {
        std::println(stderr, "Error inesperado ({}): {}", e.code().value(), e.what()); // Captura std system error
    }
    catch (const std::exception & e) {
        std::println(stderr, "Error inesperado {}", e.what()); // captura std exception
    }
    return EXIT_FAILURE;
}