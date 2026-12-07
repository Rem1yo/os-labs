#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

constexpr int default_port = 8080;

static volatile sig_atomic_t was_sighup = 0;
static volatile sig_atomic_t was_stop = 0;

static void signal_handler(int signal_number) {
  if (signal_number == SIGHUP) {
    was_sighup = 1;
  } else {
    was_stop = 1;
  }
}

static int parse_port(const char *text) {
  char *end = nullptr;
  errno = 0;
  long port = std::strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || port < 1 || port > 65535) {
    return -1;
  }
  return static_cast<int>(port);
}

static int create_server(int port) {
  int server_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (server_fd == -1) {
    std::perror("socket");
    return -1;
  }

  int reuse = 1;
  if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == -1) {
    std::perror("setsockopt");
    close(server_fd);
    return -1;
  }

  sockaddr_in address;
  std::memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(static_cast<in_port_t>(port));

  if (bind(server_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == -1) {
    std::perror("bind");
    close(server_fd);
    return -1;
  }
  if (listen(server_fd, SOMAXCONN) == -1) {
    std::perror("listen");
    close(server_fd);
    return -1;
  }

  // Клиент может оборвать соединение между pselect и accept:
  // блокирующий accept тогда завис бы и перестал видеть сигналы
  int flags = fcntl(server_fd, F_GETFL, 0);
  if (flags == -1 || fcntl(server_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
    std::perror("fcntl");
    close(server_fd);
    return -1;
  }
  return server_fd;
}

static int setup_signals(sigset_t *original_mask, sigset_t *wait_mask) {
  const int signals[] = {SIGHUP, SIGINT, SIGTERM};
  const std::size_t count = sizeof(signals) / sizeof(signals[0]);

  sigset_t blocked;
  sigemptyset(&blocked);
  for (std::size_t i = 0; i < count; ++i) {
    sigaddset(&blocked, signals[i]);
  }
  // Сначала блокировка, потом обработчики: иначе сигнал успел бы выставить флаг
  // до цикла, и pselect уснул бы, не заметив его
  if (sigprocmask(SIG_BLOCK, &blocked, original_mask) == -1) {
    std::perror("sigprocmask");
    return -1;
  }

  struct sigaction action;
  std::memset(&action, 0, sizeof(action));
  action.sa_handler = signal_handler;
  action.sa_mask = blocked;

  *wait_mask = *original_mask;
  for (std::size_t i = 0; i < count; ++i) {
    if (sigaction(signals[i], &action, nullptr) == -1) {
      std::perror("sigaction");
      return -1;
    }
    sigdelset(wait_mask, signals[i]);
  }
  return 0;
}

static void read_client(int *client_fd) {
  char buffer[4096];
  ssize_t received = recv(*client_fd, buffer, sizeof(buffer), MSG_DONTWAIT);
  if (received > 0) {
    std::printf("Получено байт: %zd\n", received);
    return;
  }
  if (received == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
    return;
  }
  if (received == 0) {
    std::printf("Клиент закрыл соединение\n");
  } else {
    std::perror("recv");
  }
  close(*client_fd);
  *client_fd = -1;
}

// Linux отдаёт через accept и сетевые ошибки самого нового соединения
static int is_temporary_accept_error(int error) {
  switch (error) {
    case EAGAIN:
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
    case EINTR:
    case ECONNABORTED:
    case EPROTO:
    case ENETDOWN:
    case ENOPROTOOPT:
    case EHOSTDOWN:
#ifdef ENONET
    case ENONET:
#endif
    case EHOSTUNREACH:
    case EOPNOTSUPP:
    case ENETUNREACH:
      return 1;
    default:
      return 0;
  }
}

static int accept_client(int server_fd, int *client_fd) {
  sockaddr_in peer;
  socklen_t peer_size = sizeof(peer);
  int new_fd = accept(server_fd, reinterpret_cast<sockaddr *>(&peer), &peer_size);
  if (new_fd == -1) {
    if (is_temporary_accept_error(errno)) {
      return 0;
    }
    std::perror("accept");
    return -1;
  }

  char host[INET_ADDRSTRLEN] = "?";
  inet_ntop(AF_INET, &peer.sin_addr, host, sizeof(host));
  std::printf("Новое соединение: %s:%u\n", host, static_cast<unsigned>(ntohs(peer.sin_port)));

  if (*client_fd == -1 && new_fd < FD_SETSIZE) {
    *client_fd = new_fd;
    std::printf("Соединение оставлено\n");
  } else {
    close(new_fd);
    std::printf("Соединение закрыто: клиент уже есть\n");
  }
  return 0;
}

static int serve(int server_fd, const sigset_t *wait_mask) {
  int client_fd = -1;
  int status = 0;

  while (!was_stop) {
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(server_fd, &read_fds);
    int max_fd = server_fd;
    if (client_fd != -1) {
      FD_SET(client_fd, &read_fds);
      if (client_fd > max_fd) {
        max_fd = client_fd;
      }
    }

    // Сигналы разблокированы только внутри этого вызова и в окне после него
    int ready = pselect(max_fd + 1, &read_fds, nullptr, nullptr, nullptr, wait_mask);
    int pselect_error = errno;

    // Linux при уже готовых дескрипторах возвращается из pselect, не вызывая
    // обработчик. Без этого окна поток данных откладывал бы сигнал бесконечно
    if (ready >= 0) {
      sigset_t blocked_mask;
      if (sigprocmask(SIG_SETMASK, wait_mask, &blocked_mask) == -1 ||
          sigprocmask(SIG_SETMASK, &blocked_mask, nullptr) == -1) {
        std::perror("sigprocmask");
        status = -1;
        break;
      }
    }

    if (was_sighup) {
      was_sighup = 0;
      std::printf("Получен сигнал SIGHUP\n");
    }
    if (ready == -1) {
      // После ошибки содержимое read_fds не определено
      if (pselect_error == EINTR) {
        continue;
      }
      errno = pselect_error;
      std::perror("pselect");
      status = -1;
      break;
    }

    // Клиент раньше accept: замеченное отключение сразу освобождает место
    if (client_fd != -1 && FD_ISSET(client_fd, &read_fds)) {
      read_client(&client_fd);
    }
    if (FD_ISSET(server_fd, &read_fds) && accept_client(server_fd, &client_fd) == -1) {
      status = -1;
      break;
    }
  }

  if (client_fd != -1) {
    close(client_fd);
  }
  return status;
}

int main(int argc, char *argv[]) {
  int port = default_port;
  if (argc > 2 || (argc == 2 && (port = parse_port(argv[1])) == -1)) {
    std::fprintf(stderr, "Использование: %s [порт 1-65535]\n", argv[0]);
    return EXIT_FAILURE;
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  sigset_t original_mask;
  sigset_t wait_mask;
  if (setup_signals(&original_mask, &wait_mask) == -1) {
    return EXIT_FAILURE;
  }

  int server_fd = create_server(port);
  if (server_fd == -1) {
    return EXIT_FAILURE;
  }
  if (server_fd >= FD_SETSIZE) {
    std::fprintf(stderr, "Дескриптор %d не помещается в fd_set\n", server_fd);
    close(server_fd);
    return EXIT_FAILURE;
  }
  std::printf("Сервер слушает порт %d, PID %ld\n", port, static_cast<long>(getpid()));

  int status = serve(server_fd, &wait_mask);

  close(server_fd);
  sigprocmask(SIG_SETMASK, &original_mask, nullptr);
  std::printf("Завершение работы\n");
  return status == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
